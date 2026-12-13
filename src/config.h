// config.h — s1.toml loading, {env:VAR} expansion and validation.
//
// Both tiers and the decider must be fully configured; the proxy refuses to
// start otherwise.
#ifndef S1_CONFIG_H
#define S1_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include "str.h"

// What to do with a request when the decider cannot produce a decision.
typedef enum { S1_ON_ERROR_TOP, S1_ON_ERROR_FLASH, S1_ON_ERROR_FAIL, S1_ON_ERROR_HA } s1_on_error;

const char *s1_on_error_str(s1_on_error value);

typedef struct {
    char *host;
    uint16_t port;
} s1_server_config;

typedef struct {
    // OpenAI-compatible base URL, without a trailing slash (.../v1).
    char *base_url;
    // NULL when absent: no Authorization header is sent.
    char *api_key;
    char *model;
    // Whole-request timeout in seconds; false means wait forever.
    bool has_timeout_secs;
    uint64_t timeout_secs;
    // Clamp for the client's requested output tokens.
    bool has_max_output_tokens;
    uint64_t max_output_tokens;
} s1_tier_config;

typedef struct {
    char *url;
    char *api_key;
    char *model;
    uint64_t timeout_ms;
    // Route to the top tier when p(top) >= threshold.
    double threshold;
    s1_on_error on_error;
    // How long a decision is reused for follow-up steps of one user turn.
    uint64_t sticky_ttl_secs;
} s1_decider_config;

typedef struct {
    s1_server_config server;
    s1_tier_config top;
    s1_tier_config flash;
    s1_decider_config decider;
} s1_config;

typedef enum { S1_CFG_READ, S1_CFG_PARSE, S1_CFG_INVALID } s1_config_error_kind;

typedef struct {
    s1_config_error_kind kind;
    char *message;
    s1_str_list problems;
} s1_config_error;

typedef struct {
    bool ok;
    s1_config value;
    s1_config_error error;
} s1_config_result;

// The environment resolver: a heap string, or NULL when the variable is unset.
typedef struct {
    char *(*fn)(const char *name, void *cls);
    void *cls;
} s1_env_fn;

// The resolver that reads the process environment.
extern const s1_env_fn s1_env_process;

// Read a file and parse it, resolving {env:VAR} from the environment.
bool s1_config_load(const char *path, s1_config_result *out);
// Parse and validate; `env` resolves {env:VAR} references.
bool s1_config_parse(const char *text, s1_env_fn env, s1_config_result *out);

// Replace every {env:VAR} in `value`. On success *out is a heap string; on
// failure *missing carries the first unset variable's name.
bool s1_expand_env(const char *value, s1_env_fn env, char **out, char **missing);

void s1_config_result_free(s1_config_result *result);

#endif  // S1_CONFIG_H
