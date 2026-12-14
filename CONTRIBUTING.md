# Contributing

Thank you for helping. Two rules keep the project's history trustworthy and its dual
license (GPL v3 or commercial, see [README](README.md#license)) possible.

## 1. Signed commits

Every commit must carry a cryptographic signature (SSH or GPG) made with a key that is
registered as a *signing key* on your GitHub account, so GitHub shows it as **Verified**.
Pull requests with unsigned or unverified commits are not merged.

With an SSH key, for example:

```
git config --global gpg.format ssh
git config --global user.signingkey ~/.ssh/id_ed25519.pub
git config --global commit.gpgsign true
```

See GitHub's guide "Signing commits" for GPG keys and for adding the key to your account.

## 2. Contributor license grant

The project is offered under the GPL v3 and, separately, under a commercial license.
That only works if the author can license every part of the code both ways. By opening a
pull request you confirm that:

- the contribution is your own work, or you have the right to submit it;
- you license it to the project under the GPL v3; and
- you grant Stanisław Wawszczak a perpetual, worldwide, non-exclusive, royalty-free,
  irrevocable right to use, modify, sublicense and distribute your contribution under
  other license terms as well, including commercial ones.

You keep the copyright in your contribution. If you cannot agree to this, please open an
issue describing the change instead of a pull request.

## Practical notes

- Keep changes focused; describe what and why in the commit message.
- Run the tests that cover your change: `tools/test.ps1` (firmware host tests) and
  `pytest` in `manager/`.
- Never commit real network addresses, device configs from an installation, credentials
  or build output; use documentation addresses (192.0.2.0/24) in examples and tests.
