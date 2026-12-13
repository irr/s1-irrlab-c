// anthropic/mod.h — Anthropic Messages front end. Both upstreams only speak
// chat completions, so requests and responses (plain and streamed) are
// translated here. Port of src/anthropic/mod.rs.
#ifndef S1_ANTHROPIC_MOD_H
#define S1_ANTHROPIC_MOD_H

#include <stdint.h>

#include "../decider.h"
#include "json.h"

// Build the decider's view of a Messages request.
s1_conversation s1_anthropic_conversation(const cJSON *body);

// Rough token count for /v1/messages/count_tokens; neither upstream offers one.
uint64_t s1_anthropic_estimate_tokens(const cJSON *body);

#endif  // S1_ANTHROPIC_MOD_H
