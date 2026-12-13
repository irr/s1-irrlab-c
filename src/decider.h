// decider.h — the routing decision: build a compact description of the
// conversation, ask the System One decider (POST /v1/decisions) which tier
// should answer, and remember the answer for follow-up steps of the same user
// turn. Port of src/decider.rs.
#ifndef S1_DECIDER_H
#define S1_DECIDER_H

#include <stdbool.h>
#include <stdint.h>

#include "config.h"
#include "json.h"
#include "upstream.h"

typedef enum { S1_ROLE_USER, S1_ROLE_ASSISTANT, S1_ROLE_TOOL } s1_role;

typedef struct {
    s1_role role;
    char *text;  // heap
} s1_turn;

// Protocol-neutral view of a request, built by the OpenAI and Anthropic front
// ends.
typedef struct {
    char *system;
    s1_turn *turns;
    size_t count;
    size_t cap;
    size_t tools;
    bool has_images;
} s1_conversation;

void s1_conversation_init(s1_conversation *conv);
// Takes ownership of `text`.
void s1_conversation_push(s1_conversation *conv, s1_role role, char *text);
void s1_conversation_free(s1_conversation *conv);

// The `state` handed to the decider. Ownership moves to the caller.
cJSON *s1_conversation_state(const s1_conversation *conv);
// Identifies one user turn of one conversation, so every step of an agent's
// tool loop maps to the same decision.
uint64_t s1_conversation_sticky_key(const s1_conversation *conv);

typedef enum { S1_SRC_DECIDER, S1_SRC_CACHE, S1_SRC_FALLBACK } s1_source;

const char *s1_source_str(s1_source source);

typedef struct {
    s1_tier tier;
    // Probability the decider gave the top tier; absent on fallback.
    bool has_p_top;
    double p_top;
    s1_source source;
    int64_t elapsed_ms;
    // Set when the decided tier's model failed and the other tier answered.
    bool has_failed_over_from;
    s1_tier failed_over_from;
} s1_decision;

// Value of the `x-s1-decision` response header; heap string.
char *s1_decision_header(const s1_decision *decision);

typedef enum { S1_DEC_HTTP, S1_DEC_STATUS, S1_DEC_ANSWER } s1_decider_error_kind;

typedef struct {
    s1_decider_error_kind kind;
    char *message;  // heap
} s1_decider_error;

typedef struct {
    bool ok;
    s1_decision decision;
    s1_decider_error error;
} s1_decide_result;

void s1_decide_result_free(s1_decide_result *result);

// p(top) from a /v1/decisions response, falling back to the hard `choice`.
bool s1_decider_p_top(const cJSON *answer, double *out);

typedef struct s1_decider s1_decider;

s1_decider *s1_decider_new(const s1_decider_config *cfg);
void s1_decider_free(s1_decider *decider);

// Pick a tier. Only fails when on_error = "fail" and the decider is unusable.
s1_decide_result s1_decider_decide(s1_decider *decider, const s1_conversation *conv);

#endif  // S1_DECIDER_H
