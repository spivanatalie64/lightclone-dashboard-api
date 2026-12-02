# lightclone-dashboard-api

A tiny, dependency-free C daemon that serves a container-status JSON
API -- a drop-in replacement for the common Node.js pattern of
"Express + dockerode" for this job.

It exposes exactly one route:

```
GET /api/containers
```

which queries the Docker Engine API over the local unix socket
(`GET /containers/json?all=1`) and returns a trimmed array:

```json
[{"Id": "...", "Names": ["/name"], "Status": "Up 2 hours",
  "Ports": [{"IP": "0.0.0.0", "PrivatePort": 80, "PublicPort": 8080,
             "Type": "tcp"}], "Host": "local"}]
```

On any Docker-side failure it answers `500 {"error": "..."}`.
Unknown routes return the same 404 page shape Express produces.

## Why

The Node version of this service idles at ~92 MB RSS and costs
~10.3 ms of CPU per request (measured against a 53-container host).
This clone, measured in the same staging configuration
(`tests/run_tests.py`, `tests/measure_cpu.py`):

| metric                       | Node original | this clone | factor |
|------------------------------|---------------|------------|--------|
| resident memory (whole tree) | 92,296 kB     | ~4,100 kB  | ~22x   |
| CPU per request              | 10.34 ms      | ~0.30 ms   | ~34x   |
| binary size                  | n/a (runtime) | 22 kB      | --     |

## Feature parity

Verified item-by-item against the original's behavior
(see `tests/run_tests.py`, which stands up a fake Docker API and
compares outputs against a reference transform of the fixture):

- same route, same port (configurable), same JSON field set and order
  (`Id`, `Names`, `Status`, `Ports`, `Host`);
- field values passed through from Docker's response (only depth-1
  keys are read, so look-alike keys inside `Labels` or nested objects
  are never mistaken for fields);
- missing fields are omitted, mirroring `JSON.stringify` dropping
  `undefined`;
- both `Content-Length` and chunked Docker responses handled;
- Docker unreachable / error status -> `500 {"error": ...}`;
- unknown routes -> 404 with Express's "Cannot GET ..." page;
- `HEAD` is answered like `GET` without a body, as Express does.

Known cosmetic differences: no `X-Powered-By` or `ETag` headers
(the original's consumer does not use them), and the `error` message
text on the 500 path is this program's own wording.

## Build

```
make            # produces ./dashboard-api, needs only a C compiler
```

## Run

Configuration is by environment only:

| variable        | default                 | meaning                    |
|-----------------|-------------------------|----------------------------|
| `PORT`          | `3010`                  | listen port                |
| `DOCKER_SOCKET` | `/var/run/docker.sock`  | Docker Engine unix socket  |
| `HOST_LABEL`    | `local`                 | value of the `Host` field  |
| `WORKERS`       | `4`                     | pre-forked worker count    |

```
PORT=3010 HOST_LABEL=host-a ./dashboard-api
```

A systemd unit example is in `examples/dashboard-api.service`.
The daemon is a small pre-forked pool: workers persist across
requests, and a stuck Docker call can only block its own worker.

## Tests

```
python3 tests/run_tests.py ./dashboard-api    # parity + behavior
python3 tests/measure_cpu.py ./dashboard-api  # CPU/RSS via cgroup v2
```

## License

Apache-2.0. See `LICENSE`.
