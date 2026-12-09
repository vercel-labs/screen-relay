# screen-relay

Run the [screen-relay](https://screen-relay.dev) CLI from Python tools such as `uvx` and `pipx`.

This package is a launcher for the screen-relay npm package, not a Python port. On the first run of a version, it installs the matching npm package with `npm` into an isolated cache directory outside your working directory, then runs the CLI directly with `node`.

## Requirements

- Node.js 22 or newer, with `node` and `npm` on your `PATH`.
- Python 3.11 or newer.
- Network access the first time you run a version, so that `npm` can download it into the launcher cache.

## Usage

```bash
uvx screen-relay install --yes   # system packages and the engine build (first time only)
uvx screen-relay up -d           # start a display, a desktop, and the engine
uvx screen-relay down
```

To keep `screen-relay` on your `PATH`, install the launcher as a tool:

```bash
uv tool install screen-relay
screen-relay up -d
```

Every argument goes to the npm CLI unchanged, and the command exits with the CLI's exit code. If `node` or `npm` is missing, the command prints an error and exits with code 1.

See the [screen-relay docs](https://screen-relay.dev/docs) for the commands, the Node SDK, and the HTTP and WebSocket API.
