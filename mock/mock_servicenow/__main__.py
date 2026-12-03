"""Run the mock: `uv run mock-servicenow --port 8099`."""

import argparse

from werkzeug.serving import run_simple

from .app import create_app


def main() -> None:
    p = argparse.ArgumentParser(description="ServiceNow REST API mock")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=8099)
    args = p.parse_args()
    run_simple(args.host, args.port, create_app(), threaded=True)


if __name__ == "__main__":
    main()
