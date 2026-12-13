// anthropic/response.h — OpenAI chat-completions response → Anthropic Messages
// response. Port of src/anthropic/response.rs.
#ifndef S1_ANTHROPIC_RESPONSE_H
#define S1_ANTHROPIC_RESPONSE_H

#include <stdbool.h>

#include "json.h"

// A fresh v4-format identifier in Anthropic's wire form ("msg_…" / "toolu_…").
char *s1_anthropic_message_id(void);
char *s1_anthropic_tool_use_id(void);

// `finish_reason` → `stop_reason`. Some servers report `stop` even when the
// turn ended in tool calls, so their presence wins.
const char *s1_anthropic_stop_reason(const char *finish_reason, bool has_tool_use);

// Reasoning text, under either name vLLM has used for it; NULL when absent.
const char *s1_anthropic_reasoning(const cJSON *message);

// Anthropic `usage` from a chat-completions `usage` object.
cJSON *s1_anthropic_usage(const cJSON *usage_value);

// Translate a complete (non-streamed) response; `model` is the model that
// answered. Ownership moves to the caller.
cJSON *s1_anthropic_from_chat(const cJSON *resp, const char *model);

#endif  // S1_ANTHROPIC_RESPONSE_H
