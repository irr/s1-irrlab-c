#include "config.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "toml.h"
#include "utf8.h"

const char *s1_on_error_str(s1_on_error value) {
    switch (value) {
        case S1_ON_ERROR_TOP:
            return "top";
        case S1_ON_ERROR_FLASH:
            return "flash";
        case S1_ON_ERROR_FAIL:
            return "fail";
        case S1_ON_ERROR_HA:
            return "ha";
    }
    return "top";
}

static char *env_from_process(const char *name, void *cls) {
    (void)cls;
    const char *value = getenv(name);
    return value != NULL ? s1_dup(value) : NULL;
}

const s1_env_fn s1_env_process = {env_from_process, NULL};

// ---- small helpers --------------------------------------------------------

static const char *const kPlaceholder = "REPLACE_ME";

static bool contains(const char *haystack, const char *needle) {
    return strstr(haystack, needle) != NULL;
}

// http(s) URL with a host, the check reqwest::Url::parse applied.
static bool valid_http_url(const char *value) {
    const char *sep = strstr(value, "://");
    if (sep == NULL) return false;

    size_t scheme_len = (size_t)(sep - value);
    char *scheme = malloc(scheme_len + 1);
    if (scheme == NULL) return false;
    for (size_t i = 0; i < scheme_len; ++i) {
        char c = value[i];
        scheme[i] = (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }
    scheme[scheme_len] = '\0';
    bool ok = strcmp(scheme, "http") == 0 || strcmp(scheme, "https") == 0;
    free(scheme);
    if (!ok) return false;

    const char *rest = sep + 3;
    const char *stop = rest + strcspn(rest, "/?#");
    // The authority, minus any userinfo.
    const char *at = memchr(rest, '@', (size_t)(stop - rest));
    const char *host = at != NULL ? at + 1 : rest;
    const char *host_end = stop;

    if (host < host_end && *host == '[') {
        const char *close = memchr(host, ']', (size_t)(host_end - host));
        if (close == NULL) return false;
        host = close + 1;
    } else {
        const char *colon = memchr(host, ':', (size_t)(host_end - host));
        if (colon != NULL) host_end = colon;
    }
    return host_end > host;
}

static char *strip_trailing_slashes(char *value) {
    size_t len = strlen(value);
    while (len > 0 && value[len - 1] == '/') value[--len] = '\0';
    return value;
}

static char *quoted(const char *value) { return s1_fmt("\"%s\"", value); }

// Shortest round-trip form of a double, the way Rust's `{}` and
// std::to_chars rendered it.
static char *format_double(double value) {
    for (int prec = 1; prec <= 17; ++prec) {
        char *text = s1_fmt("%.*g", prec, value);
        if (text == NULL) return NULL;
        if (strtod(text, NULL) == value) return text;
        free(text);
    }
    return s1_fmt("%.17g", value);
}

// ---- toml field extraction with serde-style type errors -------------------

typedef struct {
    s1_env_fn env;
    s1_str_list problems;
    // Set by a hard abort (unknown field, wrong type, unknown variant); it
    // becomes a Kind::Parse error.
    char *parse_error;
} validator;

static void validator_init(validator *v, s1_env_fn env) {
    v->env = env;
    s1_str_list_init(&v->problems);
    v->parse_error = NULL;
}

static void validator_free(validator *v) {
    s1_str_list_free(&v->problems);
    free(v->parse_error);
    validator_init(v, v->env);
}

static int vsnprintf_len(const char *fmt, va_list args) {
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    return n;
}

// Abort parsing with a serde-style message. Always returns false.
static bool abort_parse(validator *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static bool abort_parse(validator *v, const char *fmt, ...) {
    if (v->parse_error != NULL) return false;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf_len(fmt, args);
    va_end(args);
    if (n < 0) return false;
    v->parse_error = malloc((size_t)n + 1);
    if (v->parse_error == NULL) return false;
    va_start(args, fmt);
    vsnprintf(v->parse_error, (size_t)n + 1, fmt, args);
    va_end(args);
    return false;
}

static void add_problem(validator *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void add_problem(validator *v, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf_len(fmt, args);
    va_end(args);
    if (n < 0) return;
    char *text = malloc((size_t)n + 1);
    if (text == NULL) return;
    va_start(args, fmt);
    vsnprintf(text, (size_t)n + 1, fmt, args);
    va_end(args);
    s1_str_list_push_owned(&v->problems, text);
}

static void check_keys(validator *v, const char *const *keys, size_t count, const char *key,
                       const char *where) {
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(keys[i], key) == 0) return;
    }
    s1_str expected;
    s1_str_init(&expected);
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) s1_str_append_cstr(&expected, ", ");
        s1_str_append_fmt(&expected, "`%s`", keys[i]);
    }
    char *tail = s1_str_detach(&expected);
    abort_parse(v, "unknown field `%s` in %s, expected one of %s", key,
                where[0] == '\0' ? "config" : where, tail != NULL ? tail : "");
    free(tail);
}

static void check_table_keys(validator *v, const s1_toml_table *table, const char *const *known,
                             size_t known_count, const char *where) {
    for (size_t i = 0; i < table->count; ++i) {
        check_keys(v, known, known_count, table->keys[i], where);
        if (v->parse_error != NULL) return;
    }
}

// 0 on success (*out is a heap string, or NULL when the key is absent), -1 on
// a type error.
static int str_field(validator *v, const s1_toml_table *table, const char *key, const char *where,
                     char **out) {
    *out = NULL;
    const s1_toml_value *value = s1_toml_get(table, key);
    if (value == NULL) return 0;
    if (value->kind != S1_TOML_STR) {
        abort_parse(v, "invalid type for key `%s.%s`, expected a string", where, key);
        return -1;
    }
    if (value->text == NULL) return 0;
    *out = s1_dup(value->text);
    return *out != NULL ? 0 : -1;
}

static int uint_field(validator *v, const s1_toml_table *table, const char *key, const char *where,
                      uint64_t *out) {
    const s1_toml_value *value = s1_toml_get(table, key);
    if (value == NULL) return 0;
    if (value->kind != S1_TOML_INT || value->integer < 0) {
        abort_parse(v, "invalid type for key `%s.%s`, expected an unsigned integer", where, key);
        return -1;
    }
    *out = (uint64_t)value->integer;
    return 0;
}

static int double_field(validator *v, const s1_toml_table *table, const char *key,
                        const char *where, double *out) {
    const s1_toml_value *value = s1_toml_get(table, key);
    if (value == NULL) return 0;
    if (value->kind == S1_TOML_FLOAT) {
        *out = value->number;
        return 0;
    }
    if (value->kind == S1_TOML_INT) {
        *out = (double)value->integer;
        return 0;
    }
    abort_parse(v, "invalid type for key `%s.%s`, expected a number", where, key);
    return -1;
}

// ---- validation, mirroring the Rust Validator -----------------------------

// A required string: present, env-expanded, non-empty and not a placeholder.
// Takes ownership of `value` either way.
static char *required(validator *v, const char *key, char *value) {
    if (value == NULL) {
        add_problem(v, "%s is required", key);
        return NULL;
    }
    char *missing = NULL;
    char *expanded = NULL;
    if (!s1_expand_env(value, v->env, &expanded, &missing)) {
        add_problem(v, "%s references environment variable %s, which is not set", key,
                    missing != NULL ? missing : "");
        free(missing);
        free(value);
        return NULL;
    }
    free(value);
    if (s1_utf8_trimmed_empty(s1_sv_cstr(expanded)) || contains(expanded, kPlaceholder)) {
        char *shown = quoted(expanded);
        add_problem(v, "%s is not set (found %s)", key, shown != NULL ? shown : "?");
        free(shown);
        free(expanded);
        return NULL;
    }
    return expanded;
}

// Takes ownership of `value` either way.
static char *optional_field(validator *v, const char *key, char *value) {
    if (value == NULL) return NULL;
    char *missing = NULL;
    char *expanded = NULL;
    if (!s1_expand_env(value, v->env, &expanded, &missing)) {
        add_problem(v, "%s references environment variable %s, which is not set", key,
                    missing != NULL ? missing : "");
        free(missing);
        free(value);
        return NULL;
    }
    free(value);
    if (s1_utf8_trimmed_empty(s1_sv_cstr(expanded))) {
        free(expanded);
        return NULL;
    }
    return expanded;
}

static char *url_field(validator *v, const char *key, char *value) {
    char *resolved = required(v, key, value);
    if (resolved == NULL) return NULL;
    if (!valid_http_url(resolved)) {
        char *shown = quoted(resolved);
        add_problem(v, "%s is not a valid http(s) URL: %s", key, shown != NULL ? shown : "?");
        free(shown);
        free(resolved);
        return NULL;
    }
    return strip_trailing_slashes(resolved);
}

// ---- public API -----------------------------------------------------------

bool s1_expand_env(const char *value, s1_env_fn env, char **out, char **missing) {
    static const char kOpen[] = "{env:";
    const size_t open_len = sizeof(kOpen) - 1;

    s1_str result;
    s1_str_init(&result);
    s1_str rest;
    s1_str_init(&rest);
    *out = NULL;
    *missing = NULL;

    s1_str_append_cstr(&rest, value);
    bool ok = false;

    for (;;) {
        char *found = NULL;
        for (size_t i = 0; i + open_len <= rest.len; ++i) {
            if (memcmp(rest.data + i, kOpen, open_len) == 0) {
                found = rest.data + i;
                break;
            }
        }
        if (found == NULL) break;

        char *after = found + open_len;
        char *close = memchr(after, '}', (size_t)(rest.data + rest.len - after));
        if (close == NULL) break;

        size_t name_len = (size_t)(close - after);
        char *name_raw = malloc(name_len + 1);
        if (name_raw == NULL) break;
        memcpy(name_raw, after, name_len);
        name_raw[name_len] = '\0';
        char *name = s1_utf8_trim_copy(s1_sv_cstr(name_raw));
        free(name_raw);
        if (name == NULL) break;

        char *resolved = env.fn(name, env.cls);
        if (resolved == NULL) {
            *missing = name;  // ownership moves to the caller
            break;
        }
        free(name);

        s1_str_append(&result, rest.data, (size_t)(found - rest.data));
        s1_str_append_cstr(&result, resolved);
        free(resolved);

        size_t consumed = (size_t)(close - rest.data) + 1;
        memmove(rest.data, rest.data + consumed, rest.len - consumed);
        rest.len -= consumed;
    }

    if (*missing == NULL) {
        s1_str_append(&result, rest.data, rest.len);
        *out = s1_str_detach(&result);
        ok = *out != NULL;
    }
    s1_str_free(&result);
    s1_str_free(&rest);
    return ok;
}

static void config_free(s1_config *cfg) {
    free(cfg->server.host);
    cfg->server.host = NULL;
    free(cfg->top.base_url);
    cfg->top.base_url = NULL;
    free(cfg->top.api_key);
    cfg->top.api_key = NULL;
    free(cfg->top.model);
    cfg->top.model = NULL;
    free(cfg->flash.base_url);
    cfg->flash.base_url = NULL;
    free(cfg->flash.api_key);
    cfg->flash.api_key = NULL;
    free(cfg->flash.model);
    cfg->flash.model = NULL;
    free(cfg->decider.url);
    cfg->decider.url = NULL;
    free(cfg->decider.api_key);
    cfg->decider.api_key = NULL;
    free(cfg->decider.model);
    cfg->decider.model = NULL;
}

void s1_config_result_free(s1_config_result *result) {
    config_free(&result->value);
    free(result->error.message);
    result->error.message = NULL;
    s1_str_list_free(&result->error.problems);
}

bool s1_config_parse(const char *text, s1_env_fn env, s1_config_result *out) {
    s1_config_result result;
    memset(&result, 0, sizeof(result));
    s1_str_list_init(&result.error.problems);
    result.value.server.host = s1_dup("127.0.0.1");
    result.value.server.port = 1970;
    result.value.decider.timeout_ms = 3000;
    result.value.decider.threshold = 0.5;
    result.value.decider.on_error = S1_ON_ERROR_TOP;
    result.value.decider.sticky_ttl_secs = 900;
    result.error.kind = S1_CFG_INVALID;

    s1_toml_doc doc;
    char *toml_error = NULL;
    if (!s1_toml_parse(text, &doc, &toml_error)) {
        result.error.kind = S1_CFG_PARSE;
        result.error.message =
            s1_fmt("invalid TOML in config: %s", toml_error != NULL ? toml_error : "");
        free(toml_error);
        config_free(&result.value);
        *out = result;
        return false;
    }

    validator v;
    validator_init(&v, env);

    static const char *const kRootKeys[] = {"server", "top", "flash", "decider"};
    const size_t kRootCount = sizeof(kRootKeys) / sizeof(kRootKeys[0]);

    // Scalars written before any [table] header, and every [table] name.
    check_table_keys(&v, &doc.root, kRootKeys, kRootCount, "");
    for (size_t i = 0; v.parse_error == NULL && i < doc.count; ++i) {
        check_keys(&v, kRootKeys, kRootCount, doc.tables[i].name, "");
    }

    s1_config *cfg = &result.value;

    if (v.parse_error == NULL) {
        const s1_toml_table *server = s1_toml_find(&doc, "server");
        if (server != NULL) {
            static const char *const kServerKeys[] = {"host", "port"};
            check_table_keys(&v, server, kServerKeys, sizeof(kServerKeys) / sizeof(kServerKeys[0]),
                             "server");
            if (v.parse_error == NULL) {
                char *host = NULL;
                uint64_t port = 0;
                int rc = str_field(&v, server, "host", "server", &host);
                if (rc == 0) rc = uint_field(&v, server, "port", "server", &port);
                if (rc == 0 && s1_toml_get(server, "port") != NULL) {
                    if (port > 65535) {
                        abort_parse(&v, "invalid value for key `server.port`, expected u16");
                    } else {
                        cfg->server.port = (uint16_t)port;
                    }
                }
                if (v.parse_error == NULL && host != NULL) {
                    free(cfg->server.host);
                    // Ownership of `host` moves into the config.
                    cfg->server.host = host;
                    host = NULL;
                }
                free(host);
            }
        }
    }

    // ---- tiers ----
    static const char *const kTierKeys[] = {"base_url", "api_key", "model", "timeout_secs",
                                            "max_output_tokens"};
    const size_t kTierCount = sizeof(kTierKeys) / sizeof(kTierKeys[0]);

    // Every section is validated on its own: one broken section must not hide
    // the problems of the others.
    bool sections_ok = true;
    for (int which = 0; which < 2; ++which) {
        const char *name = which == 0 ? "top" : "flash";
        s1_tier_config *dst = which == 0 ? &cfg->top : &cfg->flash;
        const s1_toml_table *raw = s1_toml_find(&doc, name);
        if (raw == NULL) {
            add_problem(&v, "[%s] section is required (base_url, model)", name);
            sections_ok = false;
            continue;
        }
        check_table_keys(&v, raw, kTierKeys, kTierCount, name);
        if (v.parse_error != NULL) {
            sections_ok = false;
            continue;
        }

        char *base_url = NULL;
        char *model = NULL;
        char *api_key = NULL;
        uint64_t timeout_secs = 0;
        uint64_t max_output_tokens = 0;
        bool has_max = false;

        int rc = str_field(&v, raw, "base_url", name, &base_url);
        if (rc == 0) rc = str_field(&v, raw, "model", name, &model);
        if (rc == 0) rc = str_field(&v, raw, "api_key", name, &api_key);
        if (rc == 0) rc = uint_field(&v, raw, "timeout_secs", name, &timeout_secs);
        if (rc == 0) rc = uint_field(&v, raw, "max_output_tokens", name, &max_output_tokens);
        if (rc != 0) {
            sections_ok = false;
            free(base_url);
            free(model);
            free(api_key);
            continue;
        }

        // The field helpers only read `key`, so it lives on the stack.
        char key[32];
        snprintf(key, sizeof(key), "%s.base_url", name);
        char *resolved_url = url_field(&v, key, base_url);
        snprintf(key, sizeof(key), "%s.model", name);
        char *resolved_model = required(&v, key, model);
        snprintf(key, sizeof(key), "%s.api_key", name);
        char *resolved_key = optional_field(&v, key, api_key);
        has_max = s1_toml_get(raw, "max_output_tokens") != NULL;
        if (has_max && max_output_tokens == 0) {
            add_problem(&v, "%s.max_output_tokens must be greater than 0", name);
        }
        if (resolved_url == NULL || resolved_model == NULL) {
            sections_ok = false;
            free(resolved_url);
            free(resolved_model);
            free(resolved_key);
            continue;
        }
        dst->base_url = resolved_url;
        dst->model = resolved_model;
        dst->api_key = resolved_key;
        dst->has_timeout_secs = timeout_secs > 0;
        dst->timeout_secs = timeout_secs;
        dst->has_max_output_tokens = has_max;
        dst->max_output_tokens = max_output_tokens;
    }

    // ---- decider ----
    if (v.parse_error == NULL) {
        static const char *const kDeciderKeys[] = {
            "url", "api_key", "model", "timeout_ms", "threshold", "on_error", "sticky_ttl_secs"};
        const s1_toml_table *raw = s1_toml_find(&doc, "decider");
        if (raw == NULL) {
            add_problem(&v, "[decider] section is required (url)");
        } else {
            check_table_keys(&v, raw, kDeciderKeys, sizeof(kDeciderKeys) / sizeof(kDeciderKeys[0]),
                             "decider");
            if (v.parse_error == NULL) {
                s1_decider_config *dst = &cfg->decider;
                char *url = NULL;
                char *api_key = NULL;
                char *model = NULL;
                char *on_error_text = NULL;
                uint64_t timeout_ms = 3000;
                uint64_t sticky_ttl_secs = 900;
                double threshold = 0.5;

                int rc = str_field(&v, raw, "url", "decider", &url);
                if (rc == 0) rc = str_field(&v, raw, "api_key", "decider", &api_key);
                if (rc == 0) rc = str_field(&v, raw, "model", "decider", &model);
                if (rc == 0) rc = str_field(&v, raw, "on_error", "decider", &on_error_text);
                if (rc == 0) rc = double_field(&v, raw, "threshold", "decider", &threshold);
                if (rc == 0) rc = uint_field(&v, raw, "timeout_ms", "decider", &timeout_ms);
                if (rc == 0)
                    rc = uint_field(&v, raw, "sticky_ttl_secs", "decider", &sticky_ttl_secs);
                if (rc != 0) {
                    free(url);
                    free(api_key);
                    free(model);
                    free(on_error_text);
                } else {
                    char *resolved_url = url_field(&v, "decider.url", url);
                    char *resolved_key = optional_field(&v, "decider.api_key", api_key);
                    char *resolved_model =
                        model != NULL ? required(&v, "decider.model", model) : s1_dup("clef-flash");

                    if (!(threshold >= 0.0 && threshold <= 1.0)) {
                        char *shown = format_double(threshold);
                        add_problem(&v, "decider.threshold must be within 0..=1, got %s",
                                    shown != NULL ? shown : "?");
                        free(shown);
                    }
                    if (timeout_ms == 0)
                        add_problem(&v, "decider.timeout_ms must be greater than 0");

                    s1_on_error on_error = S1_ON_ERROR_TOP;
                    if (on_error_text != NULL) {
                        if (strcmp(on_error_text, "top") == 0) {
                            on_error = S1_ON_ERROR_TOP;
                        } else if (strcmp(on_error_text, "flash") == 0) {
                            on_error = S1_ON_ERROR_FLASH;
                        } else if (strcmp(on_error_text, "fail") == 0) {
                            on_error = S1_ON_ERROR_FAIL;
                        } else if (strcmp(on_error_text, "ha") == 0) {
                            on_error = S1_ON_ERROR_HA;
                        } else {
                            abort_parse(&v,
                                        "unknown variant `%s`, expected one of `top`, `flash`, "
                                        "`fail`, `ha` for key `decider.on_error`",
                                        on_error_text);
                        }
                    }

                    if (v.parse_error == NULL && resolved_url != NULL && resolved_model != NULL) {
                        dst->url = resolved_url;
                        dst->api_key = resolved_key;
                        dst->model = resolved_model;
                        dst->timeout_ms = timeout_ms;
                        dst->threshold = threshold;
                        dst->on_error = on_error;
                        dst->sticky_ttl_secs = sticky_ttl_secs;
                    } else {
                        free(resolved_url);
                        free(resolved_key);
                        free(resolved_model);
                    }
                    free(on_error_text);
                }
            }
        }
    }

    s1_toml_doc_free(&doc);

    if (v.parse_error != NULL) {
        result.error.kind = S1_CFG_PARSE;
        result.error.message =
            s1_fmt("invalid TOML in config: %s", v.parse_error != NULL ? v.parse_error : "");
        config_free(cfg);
        validator_free(&v);
        *out = result;
        return false;
    }

    if (sections_ok && v.problems.count == 0) {
        result.ok = true;
        validator_free(&v);
        *out = result;
        return true;
    }

    result.error.kind = S1_CFG_INVALID;
    // The problems move into the result; empty the validator's copy so
    // validator_free does not free them twice.
    result.error.problems = v.problems;
    v.problems.items = NULL;
    v.problems.count = 0;
    v.problems.cap = 0;

    s1_str message;
    s1_str_init(&message);
    s1_str_append_cstr(&message, "invalid config:");
    for (size_t i = 0; i < result.error.problems.count; ++i) {
        s1_str_append_cstr(&message, "\n  - ");
        s1_str_append_cstr(&message, result.error.problems.items[i]);
    }
    result.error.message = s1_str_detach(&message);
    s1_str_free(&message);

    config_free(cfg);
    validator_free(&v);
    *out = result;
    return false;
}

bool s1_config_load(const char *path, s1_config_result *out) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        int err = errno;
        s1_config_result result;
        memset(&result, 0, sizeof(result));
        s1_str_list_init(&result.error.problems);
        result.error.kind = S1_CFG_READ;
        result.error.message =
            s1_fmt("cannot read config %s: %s (os error %d)", path, strerror(err), err);
        *out = result;
        return false;
    }

    s1_str text;
    s1_str_init(&text);
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), file)) > 0) {
        if (s1_str_append(&text, buf, n) != 0) break;
    }
    fclose(file);

    bool ok = s1_config_parse(text.data != NULL ? text.data : "", s1_env_process, out);
    s1_str_free(&text);
    return ok;
}
