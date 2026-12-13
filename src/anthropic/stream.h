// anthropic/stream.h — OpenAI `chat.completion.chunk` stream → Anthropic
// Messages event stream. Port of src/anthropic/stream.rs; the network loop that
// feeds the translator lives in the server, this module is the pure state
// machine plus the SSE frame parser.
#ifndef S1_ANTHROPIC_STREAM_H
#define S1_ANTHROPIC_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "json.h"

// One Anthropic SSE event: the frame name and its JSON payload (owned).
typedef struct {
    const char *event;
    cJSON *data;
} s1_sse_event;

// The wire frame: `event: <name>\ndata: <json>\n\n`; heap string.
char *s1_sse_event_encode(const s1_sse_event *event);
void s1_sse_event_free(s1_sse_event *event);

// An ordered list of events, the stand-in for std::vector<SseEvent>.
typedef struct {
    s1_sse_event *items;
    size_t count;
    size_t cap;
} s1_event_list;

void s1_event_list_init(s1_event_list *list);
// Takes ownership of `event`'s data.
void s1_event_list_push(s1_event_list *list, s1_sse_event event);
void s1_event_list_free(s1_event_list *list);

// --- SSE frame parser ---

// Incremental parser for an upstream SSE body (eventsource-stream's part):
// feed raw bytes, take the `data` payloads of every completed frame.
typedef struct s1_sse_parser s1_sse_parser;

s1_sse_parser *s1_sse_parser_new(void);
void s1_sse_parser_free(s1_sse_parser *parser);
void s1_sse_parser_feed(s1_sse_parser *parser, const char *data, size_t len);
// Data fields of all frames completed so far, in order. Each is a heap string
// the caller frees; *count receives the number.
char **s1_sse_parser_drain(s1_sse_parser *parser, size_t *count);

// --- stream translator ---

// Turns chunks into Anthropic events. Anthropic content blocks are strictly
// sequential, so a block is closed as soon as output moves on to another one.
typedef struct s1_stream_translator s1_stream_translator;

s1_stream_translator *s1_stream_translator_new(const char *model);
void s1_stream_translator_free(s1_stream_translator *translator);

// The message_start frame; caller frees the list.
s1_event_list s1_stream_translator_start(s1_stream_translator *translator);
// Events produced by one upstream chunk; caller frees the list.
s1_event_list s1_stream_translator_on_chunk(s1_stream_translator *translator, const cJSON *chunk);
// Close the message once the upstream stream has ended; caller frees the list.
s1_event_list s1_stream_translator_finish(s1_stream_translator *translator);
// A standalone error frame; caller frees it.
s1_sse_event s1_stream_translator_error_event(const char *message);

#endif  // S1_ANTHROPIC_STREAM_H
