// anthropic/request.h — Anthropic Messages request → OpenAI chat-completions
// request. Port of src/anthropic/request.rs.
#ifndef S1_ANTHROPIC_REQUEST_H
#define S1_ANTHROPIC_REQUEST_H

#include <stdbool.h>
#include <stdint.h>

#include "json.h"

typedef struct {
    bool ok;
    cJSON *value;  // the chat-completions body; NULL when !ok
    char *error;   // client-facing message when !ok
} s1_to_chat_result;

// Translate a Messages request for `model`. !ok is a client-facing message.
s1_to_chat_result s1_anthropic_to_chat(const cJSON *req, const char *model, bool has_max_output,
                                       uint64_t max_output);

void s1_to_chat_result_free(s1_to_chat_result *result);

// `system` is either a string or a list of text blocks; heap string.
char *s1_anthropic_system_text(const cJSON *system);

// Text of a `tool_result` plus any images it carries (as chat-completions
// parts). `images` is an owned array; `text` is a heap string.
typedef struct {
    char *text;
    cJSON *images;
} s1_tool_result;

s1_tool_result s1_anthropic_tool_result_content(const cJSON *content);

#endif  // S1_ANTHROPIC_REQUEST_H
