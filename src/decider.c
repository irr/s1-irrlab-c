#include "decider.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "log.h"
#include "utf8.h"

static const char *const kQuestionId = "tier";
static const char *const kInstructions =
    "A coding agent is working in a software project. Which model tier "
    "should write its next turn for the latest user request?";
static const char *const kFlashCriteria =
    "Routine coding work a small fast model handles reliably: reading, "
    "searching or listing files, running a command and reporting its output, a single-file or "
    "few-line edit with clear instructions, renames, formatting, lint or typo fixes, "
    "boilerplate, simple tests, commit messages, short explanations of code, summaries, "
    "titles, acknowledgements and other mechanical follow-ups";
static const char *const kTopCriteria =
    "Demanding software engineering that needs the strongest model: planning or "
    "implementing a feature across several files, architecture or API design, debugging a "
    "failure whose root cause is unknown, large refactors or migrations, concurrency, "
    "performance or security work, code review, long autonomous multi-step tasks with many "
    "tool calls, and vague or underspecified requirements";

// Character budgets keeping the state far below the decider's 16384-token cap.
enum {
    kRequestHead = 4000,
    kRequestTail = 2000,
    kContextTurns = 6,
    kContextChars = 500,
    kSystemChars = 800,
    kCachePruneAt = 1024,
};

static const char *role_name(s1_role role) {
    switch (role) {
        case S1_ROLE_USER:
            return "user";
        case S1_ROLE_ASSISTANT:
            return "assistant";
        case S1_ROLE_TOOL:
            return "tool";
    }
    return "user";
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Keep `head` leading and `tail` trailing code points, eliding the middle.
static char *clip(s1_sv text, size_t head, size_t tail) {
    size_t total = s1_utf8_length(text);
    if (total <= head + tail) return s1_utf8_take(text, total);

    char *start = s1_utf8_take(text, head);
    char *end = s1_utf8_skip(text, total - tail);
    if (start == NULL || end == NULL) {
        free(start);
        free(end);
        return NULL;
    }

    s1_str out;
    s1_str_init(&out);
    s1_str_append_cstr(&out, start);
    s1_str_append_cstr(&out, " \xe2\x80\xa6 ");
    s1_str_append_cstr(&out, end);
    free(start);
    free(end);
    return s1_str_detach(&out);
}

// Agents inject <system-reminder> blocks into user turns; they are not part of
// what the user asked, so they should not drive the decision.
static char *strip_reminders(s1_sv text) {
    static const char kOpen[] = "<system-reminder>";
    static const char kClose[] = "</system-reminder>";
    const size_t open_len = sizeof(kOpen) - 1;
    const size_t close_len = sizeof(kClose) - 1;

    s1_str out;
    s1_str_init(&out);
    s1_str rest;
    s1_str_init(&rest);
    s1_str_append(&rest, text.data, text.len);

    for (;;) {
        char *start = NULL;
        for (size_t i = 0; i + open_len <= rest.len; ++i) {
            if (memcmp(rest.data + i, kOpen, open_len) == 0) {
                start = rest.data + i;
                break;
            }
        }
        if (start == NULL) break;

        char *after = start + open_len;
        char *close = NULL;
        for (size_t i = 0; i + close_len <= rest.len - (size_t)(after - rest.data); ++i) {
            if (memcmp(after + i, kClose, close_len) == 0) {
                close = after + i;
                break;
            }
        }
        if (close == NULL) break;

        s1_str_append(&out, rest.data, (size_t)(start - rest.data));
        size_t consumed = (size_t)(close - rest.data) + close_len;
        memmove(rest.data, rest.data + consumed, rest.len - consumed);
        rest.len -= consumed;
    }

    s1_str_append(&out, rest.data, rest.len);
    char *stripped = s1_str_detach(&out);
    s1_str_free(&out);
    s1_str_free(&rest);

    if (stripped == NULL) return NULL;
    if (s1_utf8_trimmed_empty(s1_sv_cstr(stripped))) {
        free(stripped);
        return s1_utf8_take(text, text.len);
    }
    return stripped;
}

static char *format_p(double value) { return s1_fmt("%.4f", value); }

// ---- conversation ---------------------------------------------------------

void s1_conversation_init(s1_conversation *conv) {
    conv->system = NULL;
    conv->turns = NULL;
    conv->count = 0;
    conv->cap = 0;
    conv->tools = 0;
    conv->has_images = false;
}

void s1_conversation_push(s1_conversation *conv, s1_role role, char *text) {
    if (conv->count + 1 > conv->cap) {
        size_t cap = conv->cap ? conv->cap * 2 : 8;
        s1_turn *turns = realloc(conv->turns, cap * sizeof(*turns));
        if (turns == NULL) {
            free(text);
            return;
        }
        conv->turns = turns;
        conv->cap = cap;
    }
    conv->turns[conv->count].role = role;
    conv->turns[conv->count].text = text;
    conv->count++;
}

void s1_conversation_free(s1_conversation *conv) {
    for (size_t i = 0; i < conv->count; ++i) free(conv->turns[i].text);
    free(conv->turns);
    free(conv->system);
    s1_conversation_init(conv);
}

// Index of the last turn the user actually wrote (not a tool result); SIZE_MAX
// when there is none.
static size_t latest_user(const s1_conversation *conv) {
    for (size_t i = conv->count; i-- > 0;) {
        if (conv->turns[i].role == S1_ROLE_USER &&
            !s1_utf8_trimmed_empty(s1_sv_cstr(conv->turns[i].text))) {
            return i;
        }
    }
    return (size_t)-1;
}

cJSON *s1_conversation_state(const s1_conversation *conv) {
    size_t latest = latest_user(conv);
    char *request =
        latest != (size_t)-1 ? strip_reminders(s1_sv_cstr(conv->turns[latest].text)) : NULL;
    if (request == NULL) request = s1_dup("");

    // Gather the context lines first, then keep only the last few.
    s1_str_list lines;
    s1_str_list_init(&lines);
    for (size_t i = 0; i < conv->count; ++i) {
        if (latest != (size_t)-1 && i == latest) continue;
        if (s1_utf8_trimmed_empty(s1_sv_cstr(conv->turns[i].text))) continue;

        char *clean = strip_reminders(s1_sv_cstr(conv->turns[i].text));
        char *trimmed = clean != NULL ? s1_utf8_trim_copy(s1_sv_cstr(clean)) : NULL;
        free(clean);
        if (trimmed == NULL) continue;

        char *clipped = clip(s1_sv_cstr(trimmed), kContextChars, 0);
        free(trimmed);
        if (clipped == NULL) continue;

        char *line = s1_fmt("%s: %s", role_name(conv->turns[i].role), clipped);
        free(clipped);
        if (line == NULL) continue;
        s1_str_list_push_owned(&lines, line);
    }

    cJSON *context = s1_json_arr();
    size_t first = lines.count > kContextTurns ? lines.count - kContextTurns : 0;
    for (size_t i = first; i < lines.count; ++i) {
        s1_json_add(context, s1_json_text(lines.items[i]));
    }
    s1_str_list_free(&lines);

    char *trimmed_request = s1_utf8_trim_copy(s1_sv_cstr(request));
    free(request);
    char *clipped_request = trimmed_request != NULL
                                ? clip(s1_sv_cstr(trimmed_request), kRequestHead, kRequestTail)
                                : NULL;
    free(trimmed_request);

    char *trimmed_system = s1_utf8_trim_copy(s1_sv_cstr(conv->system != NULL ? conv->system : ""));
    char *clipped_system =
        trimmed_system != NULL ? clip(s1_sv_cstr(trimmed_system), kSystemChars, 0) : NULL;
    free(trimmed_system);

    cJSON *state = s1_json_obj();
    s1_json_set(state, "latest_user_request",
                s1_json_text(clipped_request != NULL ? clipped_request : ""));
    free(clipped_request);
    s1_json_set(state, "recent_context", context);
    s1_json_set(state, "system_prompt_excerpt",
                s1_json_text(clipped_system != NULL ? clipped_system : ""));
    free(clipped_system);
    s1_json_set(state, "turns", s1_json_num((double)conv->count));
    s1_json_set(state, "tools_available", s1_json_num((double)conv->tools));
    s1_json_set(state, "has_images", s1_json_bool(conv->has_images));
    s1_json_set(state, "last_turn_is_tool_result",
                s1_json_bool(conv->count > 0 && conv->turns[conv->count - 1].role == S1_ROLE_TOOL));
    return state;
}

uint64_t s1_conversation_sticky_key(const s1_conversation *conv) {
    // FNV-1a over a canonical encoding; only within-process stability matters
    // (the Rust version used the std DefaultHasher the same way).
    const s1_turn *first_user = NULL;
    for (size_t i = 0; i < conv->count; ++i) {
        if (conv->turns[i].role == S1_ROLE_USER) {
            first_user = &conv->turns[i];
            break;
        }
    }
    size_t latest = latest_user(conv);

    s1_str encoded;
    s1_str_init(&encoded);
    s1_str_append_cstr(&encoded, conv->system != NULL ? conv->system : "");
    s1_str_append(&encoded, "\x1f", 1);
    if (first_user != NULL) {
        s1_str_append_cstr(&encoded, first_user->text);
    } else {
        s1_str_append(&encoded, "\x01", 1);
    }
    s1_str_append(&encoded, "\x1f", 1);
    if (latest != (size_t)-1) {
        s1_str_append_fmt(&encoded, "%zu", latest);
    } else {
        s1_str_append(&encoded, "\x01", 1);
    }
    s1_str_append(&encoded, "\x1f", 1);
    if (latest != (size_t)-1) {
        s1_str_append_cstr(&encoded, conv->turns[latest].text);
    } else {
        s1_str_append(&encoded, "\x01", 1);
    }

    uint64_t hash = 1469598103934665603ULL;
    for (size_t i = 0; i < encoded.len; ++i) {
        hash ^= (unsigned char)encoded.data[i];
        hash *= 1099511628211ULL;
    }
    s1_str_free(&encoded);
    return hash;
}

// ---- decisions ------------------------------------------------------------

const char *s1_source_str(s1_source source) {
    switch (source) {
        case S1_SRC_DECIDER:
            return "decider";
        case S1_SRC_CACHE:
            return "cache";
        case S1_SRC_FALLBACK:
            return "fallback";
    }
    return "decider";
}

char *s1_decision_header(const s1_decision *decision) {
    s1_str header;
    s1_str_init(&header);
    if (decision->has_p_top) {
        char *p = format_p(decision->p_top);
        s1_str_append_cstr(&header, "p=");
        s1_str_append_cstr(&header, p != NULL ? p : "0.0000");
        free(p);
        s1_str_append_cstr(&header, ";src=");
        s1_str_append_cstr(&header, s1_source_str(decision->source));
    } else {
        s1_str_append_cstr(&header, "src=");
        s1_str_append_cstr(&header, s1_source_str(decision->source));
    }
    if (decision->has_failed_over_from) {
        s1_str_append_cstr(&header, ";failover_from=");
        s1_str_append_cstr(&header, s1_tier_str(decision->failed_over_from));
    }
    return s1_str_detach(&header);
}

void s1_decide_result_free(s1_decide_result *result) {
    free(result->error.message);
    result->error.message = NULL;
}

bool s1_decider_p_top(const cJSON *answer, double *out) {
    char *pointer = s1_fmt("/answers/%s", kQuestionId);
    const cJSON *tier = pointer != NULL ? s1_json_ptr(answer, pointer) : NULL;
    free(pointer);
    if (tier == NULL) return false;

    double p = 0.0;
    if (s1_json_get_f64_at(tier, "/probabilities/top", &p)) {
        if (out != NULL) *out = p;
        return true;
    }
    const char *choice = NULL;
    if (!s1_json_get_str(tier, "choice", &choice)) return false;
    if (strcmp(choice, "top") == 0) {
        if (out != NULL) *out = 1.0;
        return true;
    }
    if (strcmp(choice, "flash") == 0) {
        if (out != NULL) *out = 0.0;
        return true;
    }
    return false;
}

// ---- sticky cache ---------------------------------------------------------

typedef struct cache_entry {
    uint64_t key;
    s1_tier tier;
    double p;
    int64_t at_ms;
    struct cache_entry *next;
} cache_entry;

#define S1_DECIDER_BUCKETS 256

struct s1_decider {
    s1_decider_config cfg;
    pthread_mutex_t mu;
    cache_entry *buckets[S1_DECIDER_BUCKETS];
    size_t size;
};

s1_decider *s1_decider_new(const s1_decider_config *cfg) {
    s1_decider *d = calloc(1, sizeof(*d));
    if (d == NULL) return NULL;
    d->cfg.url = s1_dup(cfg->url);
    d->cfg.api_key = cfg->api_key != NULL ? s1_dup(cfg->api_key) : NULL;
    d->cfg.model = s1_dup(cfg->model);
    d->cfg.timeout_ms = cfg->timeout_ms;
    d->cfg.threshold = cfg->threshold;
    d->cfg.on_error = cfg->on_error;
    d->cfg.sticky_ttl_secs = cfg->sticky_ttl_secs;
    pthread_mutex_init(&d->mu, NULL);
    return d;
}

void s1_decider_free(s1_decider *decider) {
    if (decider == NULL) return;
    for (size_t i = 0; i < S1_DECIDER_BUCKETS; ++i) {
        cache_entry *entry = decider->buckets[i];
        while (entry != NULL) {
            cache_entry *next = entry->next;
            free(entry);
            entry = next;
        }
    }
    free(decider->cfg.url);
    free(decider->cfg.api_key);
    free(decider->cfg.model);
    pthread_mutex_destroy(&decider->mu);
    free(decider);
}

static bool cached(s1_decider *d, uint64_t key, s1_tier *tier, double *p) {
    pthread_mutex_lock(&d->mu);
    size_t bucket = (size_t)(key % S1_DECIDER_BUCKETS);
    for (cache_entry *e = d->buckets[bucket]; e != NULL; e = e->next) {
        if (e->key != key) continue;
        int64_t ttl = (int64_t)d->cfg.sticky_ttl_secs * 1000;
        if (monotonic_ms() - e->at_ms >= ttl) {
            pthread_mutex_unlock(&d->mu);
            return false;
        }
        *tier = e->tier;
        *p = e->p;
        pthread_mutex_unlock(&d->mu);
        return true;
    }
    pthread_mutex_unlock(&d->mu);
    return false;
}

static void store(s1_decider *d, uint64_t key, s1_tier tier, double p) {
    if (d->cfg.sticky_ttl_secs == 0) return;
    int64_t ttl = (int64_t)d->cfg.sticky_ttl_secs * 1000;
    int64_t now = monotonic_ms();

    pthread_mutex_lock(&d->mu);
    if (d->size >= kCachePruneAt) {
        for (size_t i = 0; i < S1_DECIDER_BUCKETS; ++i) {
            cache_entry **link = &d->buckets[i];
            while (*link != NULL) {
                if (now - (*link)->at_ms >= ttl) {
                    cache_entry *dead = *link;
                    *link = dead->next;
                    free(dead);
                    d->size--;
                } else {
                    link = &(*link)->next;
                }
            }
        }
    }

    size_t bucket = (size_t)(key % S1_DECIDER_BUCKETS);
    for (cache_entry *e = d->buckets[bucket]; e != NULL; e = e->next) {
        if (e->key != key) continue;
        e->tier = tier;
        e->p = p;
        e->at_ms = now;
        pthread_mutex_unlock(&d->mu);
        return;
    }
    cache_entry *entry = calloc(1, sizeof(*entry));
    if (entry == NULL) {
        pthread_mutex_unlock(&d->mu);
        return;
    }
    entry->key = key;
    entry->tier = tier;
    entry->p = p;
    entry->at_ms = now;
    entry->next = d->buckets[bucket];
    d->buckets[bucket] = entry;
    d->size++;
    pthread_mutex_unlock(&d->mu);
}

// ---- asking ---------------------------------------------------------------

static bool ask(s1_decider *d, const s1_conversation *conv, s1_decider_error *error,
                double *out_p) {
    error->kind = S1_DEC_HTTP;
    error->message = NULL;

    cJSON *state = s1_conversation_state(conv);
    cJSON *question = s1_json_obj();
    s1_json_set(question, "type", s1_json_text("choice"));
    s1_json_set(question, "instructions", s1_json_text(kInstructions));
    cJSON *criteria = s1_json_obj();
    s1_json_set(criteria, "flash", s1_json_text(kFlashCriteria));
    s1_json_set(criteria, "top", s1_json_text(kTopCriteria));
    s1_json_set(question, "criteria", criteria);

    cJSON *questions = s1_json_obj();
    s1_json_set(questions, kQuestionId, question);

    cJSON *body = s1_json_obj();
    s1_json_set(body, "model", s1_json_text(d->cfg.model));
    s1_json_set(body, "state", state);
    s1_json_set(body, "questions", questions);

    if (s1_log_enabled(S1_LOG_DEBUG)) {
        char *dump = s1_json_dump(state);
        S1_LOG(S1_LOG_DEBUG, "asking decider state=%s", dump != NULL ? dump : "");
        free(dump);
    }

    s1_header_list headers;
    s1_header_list_init(&headers);
    if (d->cfg.api_key != NULL) {
        char *value = s1_fmt("Bearer %s", d->cfg.api_key);
        if (value != NULL) s1_header_list_push(&headers, "Authorization", value);
        free(value);
    }

    char *text = s1_json_dump(body);
    s1_reply reply =
        s1_http_post(d->cfg.url, text != NULL ? text : "{}", &headers, (long)d->cfg.timeout_ms, 0);
    s1_header_list_free(&headers);
    free(text);
    cJSON_Delete(body);

    if (!reply.ok) {
        error->kind = S1_DEC_HTTP;
        error->message =
            s1_fmt("decider request failed: %s", reply.error != NULL ? reply.error : "");
        s1_reply_free(&reply);
        return false;
    }
    if (reply.status < 200 || reply.status > 299) {
        char *snippet = s1_utf8_take(s1_sv_cstr(reply.body), 500);
        error->kind = S1_DEC_STATUS;
        error->message =
            s1_fmt("decider returned HTTP %ld: %s", reply.status, snippet != NULL ? snippet : "");
        free(snippet);
        s1_reply_free(&reply);
        return false;
    }

    cJSON *answer = s1_json_parse(reply.body);
    s1_reply_free(&reply);
    if (answer == NULL) {
        error->kind = S1_DEC_HTTP;
        error->message = s1_dup("decider request failed: error decoding response body");
        return false;
    }

    if (s1_log_enabled(S1_LOG_DEBUG)) {
        const cJSON *answers = cJSON_GetObjectItemCaseSensitive(answer, "answers");
        char *dump = s1_json_dump(answers);
        S1_LOG(S1_LOG_DEBUG, "decider answered answers=%s", dump != NULL ? dump : "null");
        free(dump);
    }

    double p = 0.0;
    if (!s1_decider_p_top(answer, &p)) {
        char *dump = s1_json_dump(answer);
        error->kind = S1_DEC_ANSWER;
        error->message =
            s1_fmt("decider response has no usable `tier` answer: %s", dump != NULL ? dump : "");
        free(dump);
        cJSON_Delete(answer);
        return false;
    }

    cJSON_Delete(answer);
    if (out_p != NULL) *out_p = p;
    return true;
}

s1_decide_result s1_decider_decide(s1_decider *decider, const s1_conversation *conv) {
    int64_t started = monotonic_ms();
    s1_decide_result result;
    memset(&result, 0, sizeof(result));

    uint64_t key = s1_conversation_sticky_key(conv);
    s1_tier tier = S1_TIER_TOP;
    double p = 0.0;
    if (cached(decider, key, &tier, &p)) {
        result.ok = true;
        result.decision.tier = tier;
        result.decision.has_p_top = true;
        result.decision.p_top = p;
        result.decision.source = S1_SRC_CACHE;
        result.decision.elapsed_ms = monotonic_ms() - started;
        return result;
    }

    s1_decider_error error;
    error.kind = S1_DEC_HTTP;
    error.message = NULL;
    if (ask(decider, conv, &error, &p)) {
        tier = p >= decider->cfg.threshold ? S1_TIER_TOP : S1_TIER_FLASH;
        store(decider, key, tier, p);
        result.ok = true;
        result.decision.tier = tier;
        result.decision.has_p_top = true;
        result.decision.p_top = p;
        result.decision.source = S1_SRC_DECIDER;
        result.decision.elapsed_ms = monotonic_ms() - started;
        return result;
    }

    s1_tier fallback = S1_TIER_TOP;
    switch (decider->cfg.on_error) {
        case S1_ON_ERROR_FAIL:
            result.error = error;
            return result;
        case S1_ON_ERROR_TOP:
        case S1_ON_ERROR_HA:
            fallback = S1_TIER_TOP;
            break;
        case S1_ON_ERROR_FLASH:
            fallback = S1_TIER_FLASH;
            break;
    }
    S1_LOG(S1_LOG_WARN, "decider unavailable error=%s fallback=%s",
           error.message != NULL ? error.message : "", s1_tier_str(fallback));
    free(error.message);
    result.ok = true;
    result.decision.tier = fallback;
    result.decision.source = S1_SRC_FALLBACK;
    result.decision.elapsed_ms = monotonic_ms() - started;
    return result;
}
