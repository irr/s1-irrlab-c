# Architecture

s1-irrlab is a single-binary C23 port of the C++ s1-irrlab: a local proxy that routes every
LLM request from a coding agent to either a **top** model or a **flash** model, decided by a
System One model *before* the request is forwarded. Module by module, `src/` mirrors the C++
`src/`: same routes, same wire formats, same defaults and messages.

The three libraries that replace the C++ build's vendored ones are all system packages:
**libmicrohttpd** for the listener (cpp-httplib), **libcjson** for JSON (nlohmann/json) and
**libcurl** for the outbound client (unchanged). `src/toml.c` is hand-rolled because no C TOML
library exists in the distro; `src/str.c`, `src/json.c`, `src/utf8.c` are the small support
layer that stands in for `std::string`, `std::vector` and `std::optional`.

## Directory Layout

```
src/
  main.c                     CLI (getopt_long), config load, logging, listen, shutdown
  config.h / config.c        s1.toml loading, {env:VAR} expansion, validation
  toml.h / toml.c            the TOML parser config.c is built on
  decider.h / decider.c      conversation state, /v1/decisions client, threshold, sticky cache
  upstream.h / upstream.c    the two tiers: URLs, headers, body rewriting
  http.h / http.c            libcurl wrapper: blocking POST/GET and s1_stream
  http_server.h / http_server.c
                             libmicrohttpd plumbing: route table, body accumulation, drain
  server.h / server.c        the routes: decide, then forward
  openai.h / openai.c        chat-completions front end (passthrough + model rewrite)
  anthropic/
    mod.h / mod.c            Messages conversation view + the token estimate
    request.h / request.c    Messages request → chat-completions request
    response.h / response.c  chat-completions response → Messages response
    stream.h / stream.c      SSE frame parser + the chunk→event state machine
  str.h / str.c              growable buffers, string views, header lists
  json.h / json.c            cJSON helpers: construction, pointers, equality, typed access
  utf8.h / utf8.c            code-point counting, clipping, trimming
  log.h / log.c              one line per event on stdout
  error.h / error.c          errors shaped for whichever dialect the caller speaks
tests/
  unit.c                     unit tests (config, decider, upstream, both translators)
  e2e.c                      end-to-end tests: the real proxy against mock upstreams
  mock.h / mock.c            scriptable in-process HTTP mocks
  test_util.h / test_util.c  the doctest-style harness (TEST_CASE/CHECK/REQUIRE)
```

Build: plain GNU `make`. Release → `dist/s1` (tree `build/`), debug → `build-debug/` for
gdb/lldb. `.vscode/` holds the debug/build tasks for both debuggers.

## Startup Flow (main.c)

1. `getopt_long` over `-c/--config`, `-h/--help`, `-v/--version`; an explicit `--config` wins
   over `$S1_CONFIG`, which wins over `./s1.toml`
2. `s1_log_init_from_env` reads `S1_LOG_LEVEL` once
3. `s1_config_load` parses and validates; every problem is listed and the process exits 1
4. The three tiers/decider settings are logged, then `s1_server_start` binds and listens
5. `SIGINT`/`SIGTERM` write one byte to a self-pipe; a watcher thread blocked on it wakes,
   drains the in-flight requests (bounded at 5 s) and stops the daemon
6. `pthread_join` on the watcher is the whole "run" loop — the process lives as long as the
   listener does

Signals cannot call into libmicrohttpd from a handler, hence the self-pipe: `MHD_stop_daemon`
from a signal handler would race the worker threads.

## Request Path

`server.c` owns five routes. Both model routes follow the same shape:

```
parse body → build conversation → decide → forward to the chosen tier → stamp the headers
```

- `POST /v1/chat/completions` (`handle_chat`) — the body is forwarded as-is apart from the
  `model` rewrite; the reply streams through untouched.
- `POST /v1/messages` (`handle_messages`) — tried against the tier's native Messages endpoint
  first; a 404/405/501 means "no Messages API here", so the request is translated to
  chat-completions and the reply translated back.
- `POST /v1/messages/count_tokens` — a local characters/4 estimate; no upstream call.
- `GET /v1/models`, `GET /health` — the virtual model list and a config summary with keys
  redacted.
- Anything else falls through to `handle_fallback`, which shapes the 404 in the caller's
  dialect.

`dispatch_chat` and `ask_tier` implement high availability: when `decider.on_error = "ha"`
and the chosen tier is unreachable or answers 5xx/401/403/404/408/429, the request is retried
on the other tier and the decision records `failover_from`. Failover always happens before the
first byte of the reply is forwarded, so a stream that breaks midway is never restarted.

The decider (`decider.c`) is consulted before any upstream call. Its answer is cached under an
FNV-1a key over (system prompt, first user message, latest user-message index) so an agent's
whole tool loop reuses one decision; entries expire `sticky_ttl_secs` after they were made and
the cache is pruned past 1024 entries.

## Streaming

Two different streaming paths live in `server.c`:

- **Passthrough** (`forward_stream`) copies upstream bytes to the client verbatim, dropping
  hop-by-hop headers.
- **Translated** (`forward_translated_stream`) feeds the upstream SSE body through
  `anthropic/stream.c`: an `SseParser` splits frames, each chunk goes through the
  `StreamTranslator` state machine, and the resulting Anthropic events are re-encoded. A ping
  frame goes out every 15 s of upstream silence so an idle connection is not reaped, and the
  closing `message_delta`/`message_stop` batch is emitted when the upstream ends.

Outbound, `http.c`'s `s1_stream` runs the transfer on its own thread so the response head is
available for routing decisions while the body is still arriving. A cancel closes the socket
from `CURLOPT_SOCKOPTFUNCTION` + `shutdown()`, which also unblocks a transfer stuck mid-body.
Up to 8 MiB of unread body is buffered before the worker blocks.

## Concurrency and Shutdown

`http_server.c` runs one libmicrohttpd daemon with `MHD_USE_INTERNAL_POLLING_THREAD` and a
32-thread pool (the C++ build's `CPPHTTPLIB_THREAD_POOL_COUNT`). Request bodies are
accumulated in the access handler with a 64 MiB cap; an in-flight counter plus a condition
variable backs `s1_http_server_drain`, which the watcher thread uses for a graceful shutdown.

The sticky cache is mutex-protected; everything else is per-request state.

## Testing

`make test` builds and runs both binaries. `tests/mock.c` provides scriptable in-process HTTP
mocks on the same `http_server` the proxy uses, so the end-to-end tests need nothing beyond
loopback — and because the proxy runs in-process with the test, breakpoints in `src/` fire
while debugging `s1_e2e`. `tests/test_util.c` is a small doctest stand-in: cases are named
`"<area>: <subject>"` and `--test-case=<glob>` selects them.

## Notes on the Port

- JSON key insertion order is a wire contract: cJSON chains children in insertion order, which
  the passthrough paths rely on when they re-serialize client bodies.
- `anthropic/stream.c` appends `"type"` after `index`/`content_block` in `new_event`, matching
  the C++ event layout byte for byte.
- Identifier generation (`anthropic/response.c`) uses a `_Thread_local` xorshift128+ seeded
  from `getrandom()` with the bytes extracted explicitly, so it does not depend on endianness.
- The C++ build's `constexpr` constants are `#define`s and `enum`s here; nothing in the code
  depends on constant evaluation.
- Ownership is by convention and nowhere encoded in the type: `s1_http_response` borrows its
  `content_type` and body, `s1_stream_wait_head` moves the header list out to the caller, and
  `s1_to_chat_result_free` owns the translated body. The leaks ASan found while porting were
  all of that kind, so a new call site should say who frees what.
- `s1_server_stop` and `s1_mock_free` drain in-flight requests before tearing anything down;
  a responder that outlives its caller is a use-after-free, not a leak.
