# Nexilis documentation

Nexilis is a C++20 client/server library with C, C#, and LuaJIT interfaces. Start with the [quick start](quickstart.md) for a first running example and an API walkthrough, or the [repository README](../README.md) for a local build.

## Project structure

| Path | Contents |
| --- | --- |
| `nexilis/` | Native C++ library and C API |
| `bindings/csharp/` | C# wrapper for the native library |
| `bindings/lua/` | LuaJIT client wrapper for the C API |
| `examples/` | Standalone C++ examples |
| `tests/` | Native, C API, and C# tests |
| `scripts/` | Build and quality-check scripts |

See [dependencies](dependencies.md), [network ports](ports.md), the [message protocol](server_message.md), [commands and packets](commands.md), and the [bindings guide](../bindings/README.md) for details.

## Testing

The native test suites need GoogleTest and a configured Nexilis build. Both the C++ and C API test targets require C++20, including when configured separately from the library. After `make install`, run `make test-cpp` and `make test-c`. C# tests also require the .NET SDK; run `make test-csharp`. `make test-lua` requires LuaJIT and runs a local TCP/UDP server. `make test-examples` builds and runs the examples. `make test` runs all suites, including Premake, which requires Premake 5.

The CI workflow in [`.github/workflows/ci.yml`](../.github/workflows/ci.yml) shows the dependencies used for each check.

Run `make cppcheck` locally to use the same analysis command as CI. Both paths
require Cppcheck 2.22.0; the script reports a version mismatch before scanning.
CI builds that version from the upstream 2.22.0 tag. Install the same version
locally if your distribution provides another release. The script also needs
`unbuffer` from Expect. Both runs analyze as a 64-bit Unix target.

`make format`, `make pre-commit`, and `make pre-commit-all` accept clang-format
23.1.x, including system installations. CI installs 23.1.1; install it with
`python -m pip install clang-format==23.1.1` if needed.

See [weekly releases](releases.md) for automated patch versioning and Doxygen
website publishing.

Server applications can call `Room::resetPlayerStats()` to clear a room's kill
and death counts before a new match. Player health and team assignments remain
available for the application to reset separately.

The Boost TCP client resolves an IPv4 hostname for its initial connection and tries the connected IPv4 address for its session connection. If that session address cannot be reached, it resolves the configured hostname again and tries its IPv4 addresses. When Boost UDP is configured with the same hostname, it uses the address of the established session connection; an explicitly different UDP address is resolved separately. A failed TCP session-port connection changes the client protocol status to `error` so callers can report the failure.
Both Boost TCP client connections disable Nagle's packet batching so small interactive commands are sent promptly.

Boost TCP and UDP client startup waits at most ten seconds for an authentication
reply; a missing reply sets the protocol status to `error`.

Server applications can call `nexilis::server::installSignalHandlers()` and then
`nexilis::server::waitForShutdown()` for graceful shutdown. On Windows this handles
Ctrl+C, Ctrl+Break, console close, logoff, and system shutdown control events. On POSIX
systems it handles SIGINT, SIGTERM, and SIGHUP. A shutdown callback registered
with `setShutdownCallback()` runs once per request on the thread calling
`waitForShutdown()`; call `clearShutdownRequested()` before waiting for another
request. Console close and system shutdown events may impose a platform deadline
on cleanup.
