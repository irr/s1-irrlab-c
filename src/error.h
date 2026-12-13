// error.h — errors shaped for whichever API the caller is speaking.
#ifndef S1_ERROR_H
#define S1_ERROR_H

#include "json.h"

typedef enum { S1_PROTO_OPENAI, S1_PROTO_ANTHROPIC } s1_protocol;

const char *s1_protocol_str(s1_protocol protocol);

// The JSON body rendered for an error in the caller's dialect.
cJSON *s1_api_error_body(s1_protocol protocol, int status, const char *message);
// The Anthropic error body: {"type":"error","error":{"type":..., "message":...}}.
cJSON *s1_anthropic_error(int status, const char *message);
// Pull a human-readable message out of an upstream error body; heap string.
char *s1_upstream_message(const char *body);

#endif  // S1_ERROR_H
