#include "http.h"

#include <curl/curl.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

// ---- shared plumbing ------------------------------------------------------

static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void global_init(void) { curl_global_init(CURL_GLOBAL_ALL); }

static void http_global_init(void) { pthread_once(&g_once, global_init); }

typedef struct {
    struct curl_slist *raw;
} slist;

static void slist_init(slist *l) { l->raw = NULL; }

static void slist_free(slist *l) {
    curl_slist_free_all(l->raw);
    l->raw = NULL;
}

static void slist_append(slist *l, const char *entry) { l->raw = curl_slist_append(l->raw, entry); }

// ---- header block ---------------------------------------------------------

static void trim_ws(char *text) {
    size_t len = strlen(text);
    size_t begin = 0;
    while (begin < len && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
    size_t end = len;
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
    memmove(text, text + begin, end - begin);
    text[end - begin] = '\0';
}

typedef struct {
    long status;
    bool got_status;
    s1_header_list headers;
} header_block;

static void header_block_init(header_block *hb) {
    hb->status = 0;
    hb->got_status = false;
    s1_header_list_init(&hb->headers);
}

static void header_block_free(header_block *hb) { s1_header_list_free(&hb->headers); }

// One raw header line (without the CRLF). True when it belongs to the block,
// i.e. it is not the terminating blank line.
static bool header_block_line(header_block *hb, const char *data, size_t len) {
    char *text = malloc(len + 1);
    if (text == NULL) return false;
    memcpy(text, data, len);
    text[len] = '\0';

    size_t n = strlen(text);
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = '\0';

    bool belongs = true;
    if (n == 0) {
        belongs = false;
    } else if (strncmp(text, "HTTP/", 5) == 0) {
        // A status line: another header block begins (redirect or 1xx).
        // Only real (2xx+) statuses become the response's status.
        s1_header_list_free(&hb->headers);
        s1_header_list_init(&hb->headers);
        char *space = strchr(text, ' ');
        if (space != NULL) {
            long code = strtol(space + 1, NULL, 10);
            if (code >= 200) {
                hb->status = code;
                hb->got_status = true;
            }
        }
    } else {
        char *colon = strchr(text, ':');
        if (colon != NULL) {
            *colon = '\0';
            char *name = text;
            char *value = colon + 1;
            trim_ws(name);
            trim_ws(value);
            if (name[0] != '\0') s1_header_list_push(&hb->headers, name, value);
        }
    }

    free(text);
    return belongs;
}

// ---- blocking helpers -----------------------------------------------------

typedef struct {
    header_block head;
    s1_str body;
} buffered;

static size_t buffered_on_header(char *data, size_t size, size_t count, void *self) {
    header_block_line((header_block *)self, data, size * count);
    return size * count;
}

static size_t buffered_on_write(char *data, size_t size, size_t count, void *self) {
    s1_str_append((s1_str *)self, data, size * count);
    return size * count;
}

static void setup_common(CURL *easy, const char *url, const char *body,
                         const s1_header_list *headers, long timeout_ms, long connect_timeout_ms,
                         slist *list, char *error_buffer) {
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, error_buffer);
    if (timeout_ms > 0) curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, timeout_ms);
    if (connect_timeout_ms > 0) {
        curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, connect_timeout_ms);
    }
    // reqwest does not send "Expect: 100-continue"; suppress curl's.
    slist_append(list, "Expect:");
    for (size_t i = 0; i < headers->count; ++i) {
        char *entry = s1_fmt("%s: %s", headers->items[i].name, headers->items[i].value);
        if (entry != NULL) slist_append(list, entry);
        free(entry);
    }
    if (body != NULL) {
        slist_append(list, "Content-Type: application/json");
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(body));
    }
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, list->raw);
}

static s1_reply run_buffered(CURLcode rc, header_block *head, s1_str *body,
                             const char *error_buffer) {
    s1_reply reply;
    memset(&reply, 0, sizeof(reply));
    reply.ok = rc == CURLE_OK;
    reply.status = head->status;
    reply.body = s1_str_detach(body);
    if (reply.body == NULL) reply.body = s1_dup("");
    reply.body_len = strlen(reply.body);
    reply.headers = head->headers;  // ownership moves out
    head->headers.items = NULL;
    head->headers.count = 0;
    head->headers.cap = 0;
    if (!reply.ok) {
        const char *text = error_buffer[0] != '\0' ? error_buffer : curl_easy_strerror(rc);
        reply.error = s1_dup(text != NULL ? text : "transfer failed");
    }
    return reply;
}

s1_reply s1_http_post(const char *url, const char *body, const s1_header_list *headers,
                      long timeout_ms, long connect_timeout_ms) {
    http_global_init();
    CURL *easy = curl_easy_init();
    s1_reply reply;
    memset(&reply, 0, sizeof(reply));
    if (easy == NULL) {
        reply.error = s1_dup("cannot start the request");
        return reply;
    }

    slist list;
    slist_init(&list);
    char error_buffer[CURL_ERROR_SIZE];
    error_buffer[0] = '\0';
    buffered transfer;
    header_block_init(&transfer.head);
    s1_str_init(&transfer.body);

    setup_common(easy, url, body, headers, timeout_ms, connect_timeout_ms, &list, error_buffer);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, buffered_on_write);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &transfer.body);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, buffered_on_header);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &transfer.head);

    reply = run_buffered(curl_easy_perform(easy), &transfer.head, &transfer.body, error_buffer);

    curl_easy_cleanup(easy);
    slist_free(&list);
    header_block_free(&transfer.head);
    s1_str_free(&transfer.body);
    return reply;
}

s1_reply s1_http_get(const char *url, long timeout_ms) {
    http_global_init();
    CURL *easy = curl_easy_init();
    s1_reply reply;
    memset(&reply, 0, sizeof(reply));
    if (easy == NULL) {
        reply.error = s1_dup("cannot start the request");
        return reply;
    }

    slist list;
    slist_init(&list);
    char error_buffer[CURL_ERROR_SIZE];
    error_buffer[0] = '\0';
    buffered transfer;
    header_block_init(&transfer.head);
    s1_str_init(&transfer.body);
    s1_header_list no_headers;
    s1_header_list_init(&no_headers);

    setup_common(easy, url, NULL, &no_headers, timeout_ms, 0, &list, error_buffer);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, buffered_on_write);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &transfer.body);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, buffered_on_header);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &transfer.head);

    reply = run_buffered(curl_easy_perform(easy), &transfer.head, &transfer.body, error_buffer);

    curl_easy_cleanup(easy);
    slist_free(&list);
    header_block_free(&transfer.head);
    s1_str_free(&transfer.body);
    return reply;
}

void s1_reply_free(s1_reply *reply) {
    free(reply->body);
    reply->body = NULL;
    s1_header_list_free(&reply->headers);
    free(reply->error);
    reply->error = NULL;
}

// ---- streamed POST --------------------------------------------------------

// FIFO of heap chunks; the C stand-in for std::deque<std::string>.
typedef struct chunk_node {
    char *data;
    size_t len;
    struct chunk_node *next;
} chunk_node;

typedef struct {
    chunk_node *head;
    chunk_node *tail;
    size_t count;
    size_t bytes;
} chunk_queue;

static void chunk_queue_init(chunk_queue *q) {
    q->head = NULL;
    q->tail = NULL;
    q->count = 0;
    q->bytes = 0;
}

static void chunk_queue_push(chunk_queue *q, const char *data, size_t len) {
    chunk_node *node = malloc(sizeof(*node));
    if (node == NULL) return;
    node->data = malloc(len + 1);
    if (node->data == NULL) {
        free(node);
        return;
    }
    memcpy(node->data, data, len);
    node->data[len] = '\0';
    node->len = len;
    node->next = NULL;
    if (q->tail == NULL) {
        q->head = node;
    } else {
        q->tail->next = node;
    }
    q->tail = node;
    ++q->count;
    q->bytes += len;
}

// Pops the front chunk; *out takes ownership, *len receives its size.
static bool chunk_queue_pop(chunk_queue *q, char **out, size_t *len) {
    chunk_node *node = q->head;
    if (node == NULL) return false;
    q->head = node->next;
    if (q->tail == node) q->tail = NULL;
    --q->count;
    q->bytes -= node->len;
    *out = node->data;
    if (len != NULL) *len = node->len;
    free(node);
    return true;
}

static void chunk_queue_free(chunk_queue *q) {
    chunk_node *node = q->head;
    while (node != NULL) {
        chunk_node *next = node->next;
        free(node->data);
        free(node);
        node = next;
    }
    chunk_queue_init(q);
}

#define S1_STREAM_MAX_BUFFERED (8u * 1024u * 1024u)

struct s1_stream {
    // Fixed at construction (curl reads them during the transfer).
    char *url;
    char *body;
    s1_header_list headers;
    long timeout_ms;
    long connect_timeout_ms;

    // Worker-thread-owned curl state.
    CURL *easy;
    slist list;
    char error_buffer[CURL_ERROR_SIZE];
    header_block head;

    // Shared with the consumer. `fd` is written from the sockopt callback.
    atomic_int fd;

    pthread_t worker;
    bool worker_started;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool head_ready;
    bool published_ok;
    long published_status;
    s1_header_list published_headers;
    char *published_error;
    chunk_queue chunks;
    bool body_done;
    bool body_ok;
    char *error;
    bool cancel;
};

static void stream_publish_head_locked(s1_stream *s, bool ok, const char *err) {
    if (s->head_ready) return;
    s->published_ok = ok;
    s->published_status = s->head.status;
    s->published_headers = s->head.headers;  // ownership moves out
    s->head.headers.items = NULL;
    s->head.headers.count = 0;
    s->head.headers.cap = 0;
    s->published_error = err != NULL ? s1_dup(err) : NULL;
    s->head_ready = true;
}

static void stream_finish_locked(s1_stream *s, bool done_ok, const char *err) {
    s->body_done = true;
    s->body_ok = done_ok;
    if (err != NULL) {
        free(s->error);
        s->error = s1_dup(err);
    }
    if (!s->head_ready) {
        // Responses without a body never reach on_write, so the head is
        // published here from what the header callback collected.
        if (s->head.got_status) {
            stream_publish_head_locked(s, true, NULL);
        } else {
            stream_publish_head_locked(s, false,
                                       s->error != NULL ? s->error : "no response received");
        }
    }
}

static void stream_finish_locked(s1_stream *s, bool done_ok, const char *err);

// The write callback owns the backpressure: it blocks while 8 MiB are buffered
// and stops the transfer as soon as cancel() is seen.
static size_t stream_on_write(char *data, size_t size, size_t count, void *self);

static int stream_on_sockopt(void *self, curl_socket_t sockfd, curlsocktype type) {
    if (type != CURLSOCKTYPE_IPCXN) return 0;
    atomic_store(&((s1_stream *)self)->fd, (int)sockfd);
    return 0;  // CURL_SOCKOPT_OK
}

static void *stream_worker(void *arg) {
    s1_stream *s = arg;

    s->easy = curl_easy_init();
    if (s->easy == NULL) {
        pthread_mutex_lock(&s->mu);
        stream_finish_locked(s, false, "cannot start the request");
        pthread_cond_broadcast(&s->cv);
        pthread_mutex_unlock(&s->mu);
        return NULL;
    }

    setup_common(s->easy, s->url, s->body, &s->headers, s->timeout_ms, s->connect_timeout_ms,
                 &s->list, s->error_buffer);
    curl_easy_setopt(s->easy, CURLOPT_WRITEFUNCTION, stream_on_write);
    curl_easy_setopt(s->easy, CURLOPT_WRITEDATA, s);
    curl_easy_setopt(s->easy, CURLOPT_HEADERFUNCTION, buffered_on_header);
    curl_easy_setopt(s->easy, CURLOPT_HEADERDATA, &s->head);
    curl_easy_setopt(s->easy, CURLOPT_SOCKOPTFUNCTION, stream_on_sockopt);
    curl_easy_setopt(s->easy, CURLOPT_SOCKOPTDATA, s);

    CURLcode rc = curl_easy_perform(s->easy);

    pthread_mutex_lock(&s->mu);
    const char *err = NULL;
    if (rc != CURLE_OK) {
        err = s->error_buffer[0] != '\0' ? s->error_buffer : curl_easy_strerror(rc);
    } else if (s->cancel) {
        err = "cancelled";
    }
    stream_finish_locked(s, rc == CURLE_OK && !s->cancel, err);
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

// The write callback owns the backpressure: it blocks while 8 MiB are buffered
// and stops the transfer as soon as cancel() is seen.
static size_t stream_on_write(char *data, size_t size, size_t count, void *self) {
    s1_stream *s = self;
    size_t len = size * count;

    pthread_mutex_lock(&s->mu);
    bool publish = !s->head_ready && s->head.got_status;
    pthread_mutex_unlock(&s->mu);
    if (publish) {
        pthread_mutex_lock(&s->mu);
        stream_publish_head_locked(s, true, NULL);
        pthread_mutex_unlock(&s->mu);
    }

    pthread_mutex_lock(&s->mu);
    if (s->cancel) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    while (s->chunks.bytes >= S1_STREAM_MAX_BUFFERED && !s->cancel) {
        pthread_cond_wait(&s->cv, &s->mu);
    }
    if (s->cancel) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    chunk_queue_push(&s->chunks, data, len);
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return len;
}

s1_stream *s1_stream_start(const char *url, const char *body, const s1_header_list *headers,
                           long timeout_ms, long connect_timeout_ms) {
    http_global_init();

    s1_stream *s = calloc(1, sizeof(*s));
    if (s == NULL) return NULL;

    s->url = s1_dup(url);
    s->body = s1_dup(body);
    slist_init(&s->list);
    header_block_init(&s->head);
    chunk_queue_init(&s->chunks);
    s->error_buffer[0] = '\0';
    atomic_init(&s->fd, -1);
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->headers.items = NULL;
    if (headers != NULL) {
        for (size_t i = 0; i < headers->count; ++i) {
            if (s1_header_list_push(&s->headers, headers->items[i].name, headers->items[i].value) !=
                0) {
                s1_stream_free(s);
                return NULL;
            }
        }
    }
    s->timeout_ms = timeout_ms;
    s->connect_timeout_ms = connect_timeout_ms;

    // The write callback is installed on the easy handle inside the worker, so
    // the sockopt callback has to be set there too; both live in stream_worker.
    if (pthread_create(&s->worker, NULL, stream_worker, s) != 0) {
        s1_stream_free(s);
        return NULL;
    }
    s->worker_started = true;
    return s;
}

void s1_stream_free(s1_stream *stream) {
    if (stream == NULL) return;

    s1_stream_cancel(stream);
    if (stream->worker_started) {
        pthread_join(stream->worker, NULL);
        stream->worker_started = false;
    }

    if (stream->easy != NULL) curl_easy_cleanup(stream->easy);
    slist_free(&stream->list);
    header_block_free(&stream->head);
    chunk_queue_free(&stream->chunks);
    s1_header_list_free(&stream->headers);
    s1_header_list_free(&stream->published_headers);
    free(stream->published_error);
    free(stream->error);
    free(stream->url);
    free(stream->body);
    pthread_mutex_destroy(&stream->mu);
    pthread_cond_destroy(&stream->cv);
    free(stream);
}

bool s1_stream_wait_head(s1_stream *stream, s1_stream_head *out) {
    pthread_mutex_lock(&stream->mu);
    while (!stream->head_ready) pthread_cond_wait(&stream->cv, &stream->mu);
    out->ok = stream->published_ok;
    out->status = stream->published_status;
    out->headers = stream->published_headers;  // ownership moves out
    stream->published_headers.items = NULL;
    stream->published_headers.count = 0;
    stream->published_headers.cap = 0;
    out->error = stream->published_error;
    stream->published_error = NULL;
    pthread_mutex_unlock(&stream->mu);
    return true;
}

void s1_stream_head_free(s1_stream_head *head) {
    // `headers` ownership already moved out with s1_stream_wait_head; the
    // caller decides when to release them.
    free(head->error);
    head->error = NULL;
}

bool s1_stream_next(s1_stream *stream, char **out, size_t *len, long timeout_ms, bool *timed_out) {
    *timed_out = false;
    *out = NULL;

    pthread_mutex_lock(&stream->mu);

    bool signalled = true;
    if (timeout_ms >= 0) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += deadline.tv_nsec / 1000000000L;
            deadline.tv_nsec %= 1000000000L;
        }
        while (stream->chunks.count == 0 && !stream->body_done && !stream->cancel) {
            int rc = pthread_cond_timedwait(&stream->cv, &stream->mu, &deadline);
            if (rc == ETIMEDOUT) {
                signalled = false;
                break;
            }
        }
    } else {
        while (stream->chunks.count == 0 && !stream->body_done && !stream->cancel) {
            pthread_cond_wait(&stream->cv, &stream->mu);
        }
    }

    if (!signalled) {
        *timed_out = true;
        pthread_mutex_unlock(&stream->mu);
        return false;
    }
    if (stream->chunks.count == 0) {  // body ended (or cancelled)
        pthread_mutex_unlock(&stream->mu);
        return false;
    }

    chunk_queue_pop(&stream->chunks, out, len);
    pthread_cond_broadcast(&stream->cv);
    pthread_mutex_unlock(&stream->mu);
    return true;
}

bool s1_stream_finished(s1_stream *stream) {
    pthread_mutex_lock(&stream->mu);
    bool done = stream->body_done && stream->chunks.count == 0;
    pthread_mutex_unlock(&stream->mu);
    return done;
}

bool s1_stream_body_ok(s1_stream *stream) {
    pthread_mutex_lock(&stream->mu);
    bool done = stream->body_done && stream->body_ok && stream->chunks.count == 0;
    pthread_mutex_unlock(&stream->mu);
    return done;
}

char *s1_stream_error(s1_stream *stream) {
    pthread_mutex_lock(&stream->mu);
    char *text = s1_dup(stream->error);
    pthread_mutex_unlock(&stream->mu);
    return text;
}

void s1_stream_cancel(s1_stream *stream) {
    pthread_mutex_lock(&stream->mu);
    if (stream->cancel && stream->body_done) {
        pthread_mutex_unlock(&stream->mu);
        return;
    }
    stream->cancel = true;
    int fd = atomic_load(&stream->fd);
    if (fd >= 0) shutdown(fd, SHUT_RDWR);
    pthread_cond_broadcast(&stream->cv);
    pthread_mutex_unlock(&stream->mu);
}

char *s1_stream_drain(s1_stream *stream) {
    s1_str out;
    s1_str_init(&out);
    for (;;) {
        char *chunk = NULL;
        size_t len = 0;
        bool timed_out = false;
        // Bounded like the original's 24h wait: a wedged transfer must not
        // hang the caller forever.
        if (!s1_stream_next(stream, &chunk, &len, 24 * 60 * 60 * 1000L, &timed_out)) break;
        s1_str_append(&out, chunk, len);
        free(chunk);
    }
    return s1_str_detach(&out);
}
