"""Login through someone else's accounts: openHAB (its OAuth2) or any OpenID Connect
provider (e.g. Azure Entra ID). No passwords are kept here.

Sessions live in memory (a restart logs everybody out); the cookie holds only a
random id. Every POST must carry the session's CSRF token.
"""
from __future__ import annotations

import asyncio
import base64
import hashlib
import logging
import secrets
import time
from dataclasses import dataclass, field
from urllib.parse import urlencode

import httpx
import jwt

from .settings import Options

log = logging.getLogger("gwman.auth")
COOKIE = "gwman_sid"
OH_SESSION_COOKIE = "X-OPENHAB-SESSIONID"     # openHAB UI session, Path=/ on its origin
OH_REFRESH_KEY = "openhab.ui:refreshToken"   # where the openHAB UI keeps it (localStorage)
SESSION_TTL = 12 * 3600


@dataclass
class Session:
    user: str = ""
    provider: str = ""
    csrf: str = field(default_factory=lambda: secrets.token_urlsafe(24))
    created: float = field(default_factory=time.time)
    # openHAB tokens: the same login is used for its REST API
    access_token: str = ""
    refresh_token: str = ""
    token_expires: float = 0.0
    # login in progress
    state: str = ""
    verifier: str = ""
    next_url: str = "/"
    redirect: str = ""                    # redirect_uri of the login, reused to refresh
    oh_cookie: str = ""                   # openHAB UI session cookie, when logged in from that session

    @property
    def logged_in(self) -> bool:
        return bool(self.user) and time.time() - self.created < SESSION_TTL


class AuthError(Exception):
    pass


def _pkce() -> tuple[str, str]:
    v = secrets.token_urlsafe(48)
    c = base64.urlsafe_b64encode(hashlib.sha256(v.encode()).digest()).rstrip(b"=").decode()
    return v, c


class Auth:
    def __init__(self, opt: Options):
        self.opt = opt
        self.sessions: dict[str, Session] = {}
        self._oidc_meta: dict | None = None
        self._jwks: jwt.PyJWKClient | None = None

    # -- sessions -------------------------------------------------------
    def session(self, sids: str | list[str] | None) -> tuple[str, Session]:
        """The session of the first known id (the browser may send several), or a new one."""
        now = time.time()
        for k in [k for k, s in self.sessions.items() if now - s.created > SESSION_TTL]:
            del self.sessions[k]
        for sid in [sids] if isinstance(sids, str) else (sids or []):
            if sid in self.sessions:
                return sid, self.sessions[sid]
        sid = secrets.token_urlsafe(32)
        s = self.sessions[sid] = Session()
        if self.opt.auth == "none":
            s.user, s.provider = "admin (no login)", "none"
        return sid, s

    def logout(self, sid: str | None) -> None:
        self.sessions.pop(sid or "", None)

    # -- login ----------------------------------------------------------
    def redirect_uri(self, base: str) -> str:
        # public_url may be given with or without the base path
        root = self.opt.public_url or base.rstrip("/")
        if self.opt.base_path and not root.endswith(self.opt.base_path):
            root += self.opt.base_path
        return f"{root}/auth/callback"

    async def login_url(self, s: Session, base: str) -> str:
        s.state = secrets.token_urlsafe(24)
        s.verifier, challenge = _pkce()
        cb = s.redirect = self.redirect_uri(base)
        if self.opt.auth == "openhab":
            if not self.opt.openhab_url:
                raise AuthError("GWMAN_OPENHAB_URL is not set")
            # openHAB 5.2.3+ requires client_id == redirect_uri (older ones: a prefix of it)
            q = {"response_type": "code", "client_id": cb,
                 "redirect_uri": cb, "scope": "admin", "state": s.state,
                 "code_challenge": challenge, "code_challenge_method": "S256"}
            return f"{self.opt.openhab_url}/auth?{urlencode(q)}"
        if self.opt.auth == "oidc":
            meta = await self._oidc()
            q = {"response_type": "code", "client_id": self.opt.oidc_client_id,
                 "redirect_uri": cb, "scope": "openid profile email", "state": s.state,
                 "code_challenge": challenge, "code_challenge_method": "S256"}
            return f"{meta['authorization_endpoint']}?{urlencode(q)}"
        raise AuthError("no login provider")

    async def callback(self, s: Session, code: str, state: str) -> None:
        if not s.state or not secrets.compare_digest(state or "", s.state):
            raise AuthError("login state does not match: start again")
        s.state = ""
        cb = s.redirect
        if self.opt.auth == "openhab":
            form = {"grant_type": "authorization_code", "code": code, "redirect_uri": cb,
                    "client_id": cb, "code_verifier": s.verifier}
            tok = await self._post(f"{self.opt.openhab_url}/rest/auth/token", form)
            user = tok.get("user") or {}
            if "administrator" not in (user.get("roles") or []):
                raise AuthError(f"openHAB user {user.get('name', '?')} is not an administrator")
            s.user, s.provider = user.get("name", "openHAB user"), "openhab"
            s.access_token, s.refresh_token = tok.get("access_token", ""), tok.get("refresh_token", "")
            s.token_expires = time.time() + int(tok.get("expires_in", 3600)) - 60
        else:
            meta = await self._oidc()
            form = {"grant_type": "authorization_code", "code": code, "redirect_uri": cb,
                    "client_id": self.opt.oidc_client_id, "code_verifier": s.verifier}
            if self.opt.oidc_client_secret:
                form["client_secret"] = self.opt.oidc_client_secret
            tok = await self._post(meta["token_endpoint"], form)
            claims = await asyncio.to_thread(self._check_id_token, tok.get("id_token", ""), meta)
            self._require(claims)
            s.user = claims.get("preferred_username") or claims.get("email") or claims.get("name") or claims["sub"]
            s.provider = "oidc"
        s.created = time.time()

    async def sso(self, s: Session, refresh_token: str, oh_cookie: str, client_id: str) -> None:
        """Log in from the openHAB UI's own session in the same browser.

        The panel shares openHAB's origin, so its page can read the UI's refresh token
        (localStorage) and the browser sends the UI's session cookie along. openHAB
        refreshes such a session only together with that cookie. Logging out in openHAB
        ends the session, and with it our next refresh.
        """
        if self.opt.auth != "openhab" or not self.opt.openhab_url:
            raise AuthError("login from the openHAB session needs GWMAN_AUTH=openhab")
        if not refresh_token:
            raise AuthError("no openHAB session in this browser")
        form = {"grant_type": "refresh_token", "refresh_token": refresh_token, "client_id": client_id}
        tok = await self._post(f"{self.opt.openhab_url}/rest/auth/token", form, oh_cookie)
        user = tok.get("user") or {}
        if "administrator" not in (user.get("roles") or []):
            raise AuthError(f"openHAB user {user.get('name', '?')} is not an administrator")
        s.user, s.provider = user.get("name", "openHAB user"), "openhab"
        s.access_token, s.refresh_token = tok.get("access_token", ""), tok.get("refresh_token", refresh_token)
        s.token_expires = time.time() + int(tok.get("expires_in", 3600)) - 60
        s.redirect, s.oh_cookie, s.state = client_id, oh_cookie, ""
        s.created = time.time()

    async def openhab_token(self, s: Session) -> str | None:
        """A valid openHAB access token from the login, refreshed when needed."""
        if s.provider != "openhab" or not s.refresh_token:
            return None
        if time.time() < s.token_expires:
            return s.access_token
        form = {"grant_type": "refresh_token", "refresh_token": s.refresh_token,
                "client_id": s.redirect, "redirect_uri": s.redirect}
        tok = await self._post(f"{self.opt.openhab_url}/rest/auth/token", form, s.oh_cookie)
        s.access_token = tok.get("access_token", "")
        s.refresh_token = tok.get("refresh_token", s.refresh_token)
        s.token_expires = time.time() + int(tok.get("expires_in", 3600)) - 60
        return s.access_token

    # -- helpers --------------------------------------------------------
    async def _post(self, url: str, form: dict, oh_cookie: str = "") -> dict:
        headers = {"Accept": "application/json"}
        if oh_cookie:
            headers["Cookie"] = f"{OH_SESSION_COOKIE}={oh_cookie}"
        async with httpx.AsyncClient(timeout=15) as c:
            r = await c.post(url, data=form, headers=headers)
        if r.status_code != 200:
            raise AuthError(f"token request refused: HTTP {r.status_code} {r.text[:200]}")
        return r.json()

    async def _oidc(self) -> dict:
        if self._oidc_meta is None:
            if not (self.opt.oidc_issuer and self.opt.oidc_client_id):
                raise AuthError("GWMAN_OIDC_ISSUER / GWMAN_OIDC_CLIENT_ID are not set")
            async with httpx.AsyncClient(timeout=15) as c:
                r = await c.get(f"{self.opt.oidc_issuer}/.well-known/openid-configuration")
                r.raise_for_status()
            self._oidc_meta = r.json()
            self._jwks = jwt.PyJWKClient(self._oidc_meta["jwks_uri"])
        return self._oidc_meta

    def _check_id_token(self, id_token: str, meta: dict) -> dict:
        key = self._jwks.get_signing_key_from_jwt(id_token)
        return jwt.decode(id_token, key.key, algorithms=["RS256", "RS384", "RS512", "ES256"],
                          audience=self.opt.oidc_client_id, issuer=meta["issuer"])

    def _require(self, claims: dict) -> None:
        if not self.opt.oidc_require:
            return
        name, _, value = self.opt.oidc_require.partition("=")
        got = claims.get(name.strip())
        ok = value.strip() in got if isinstance(got, list) else str(got) == value.strip()
        if not ok:
            raise AuthError(f"access needs {name}={value} in the login")
