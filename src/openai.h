// openai.h — OpenAI chat-completions front end. Requests are forwarded as-is
// apart from the `model` rewrite, so this module only reads the body for the
// decider and patches the two fields the proxy owns. Port of src/openai.rs.
#ifndef S1_OPENAI_H
#define S1_OPENAI_H

#include "decider.h"
#include "json.h"
#include "upstream.h"

// Build the decider's view of a chat-completions request.
s1_conversation s1_openai_conversation(const cJSON *body);

// Point the request at the chosen tier: its model name and output-token limit.
void s1_openai_prepare(cJSON *body, const s1_upstream *up);

#endif  // S1_OPENAI_H
