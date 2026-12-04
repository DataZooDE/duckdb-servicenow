"""Run the mock: `uv run mock-servicenow --port 8099`."""

import argparse

from .app import create_app
from .server import serve


def main() -> None:
    p = argparse.ArgumentParser(description="ServiceNow REST API mock")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=8099)
    args = p.parse_args()
    serve(create_app(), args.host, args.port).serve_forever()


if __name__ == "__main__":
    main()
