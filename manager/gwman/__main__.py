import logging

import uvicorn

from .settings import parse_options, prepare_data_dir
from .web import create_app


def main() -> None:
    logging.basicConfig(level=logging.INFO, format="gwman: %(name)s: %(message)s")
    opt = parse_options()
    prepare_data_dir(opt)
    if opt.auth == "none":
        logging.getLogger("gwman").warning("GWMAN_AUTH=none: the panel has no login")
    uvicorn.run(create_app(opt), host=opt.bind, port=opt.http_port, log_level="warning",
                proxy_headers=True, forwarded_allow_ips="*")


if __name__ == "__main__":
    main()
