// server.h — HTTP surface: decide first, then forward to the chosen tier. Port
// of src/server.rs. The routes live on a libmicrohttpd daemon the server binds
// and listens on itself, because MHD needs its handler at start-up.
#ifndef S1_SERVER_H
#define S1_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"

typedef struct s1_server s1_server;

// Bind and start listening. `port` of 0 picks an ephemeral one, readable with
// s1_server_port. Returns NULL on failure with *error set.
s1_server *s1_server_start(const s1_config *cfg, const char *host, uint16_t port, char **error);

uint16_t s1_server_port(const s1_server *server);

// Requests being handled right now.
size_t s1_server_in_flight(const s1_server *server);

// Wait until nothing is in flight, at most `timeout_ms`. True when drained.
bool s1_server_drain(s1_server *server, long timeout_ms);

// Stop accepting and release everything. In-flight requests are cut; drain
// first for a graceful shutdown.
void s1_server_stop(s1_server *server);

#endif  // S1_SERVER_H
