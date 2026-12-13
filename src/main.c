// s1 entry point: CLI, config load, logging, listen. Port of src/main.rs.
//
// Signals cannot call into libmicrohttpd from a handler, so SIGINT/SIGTERM
// only write to a self-pipe; a watcher thread drains the in-flight requests and
// stops the daemon.

#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "log.h"
#include "server.h"
#include "str.h"

static int g_pipe[2] = {-1, -1};
static s1_server *g_server;

static void on_signal(int sig) {
    (void)sig;
    if (g_pipe[1] >= 0) {
        char byte = 1;
        ssize_t written = write(g_pipe[1], &byte, 1);
        (void)written;
    }
}

static void *watcher(void *arg) {
    (void)arg;
    char buf[64];
    ssize_t n = read(g_pipe[0], buf, sizeof(buf));
    (void)n;

    // Let the requests already in flight finish, but not forever.
    s1_server_drain(g_server, 5000);
    s1_server_stop(g_server);
    g_server = NULL;
    return NULL;
}

// Shortest round-trip form of a double.
static char *fmt_double(double value) {
    for (int prec = 1; prec <= 17; ++prec) {
        char *text = s1_fmt("%.*g", prec, value);
        if (text == NULL) return NULL;
        if (strtod(text, NULL) == value) return text;
        free(text);
    }
    return s1_fmt("%.17g", value);
}

static void print_help(void) {
    printf(
        "Usage:\n"
        "  s1 [OPTION...]\n"
        "\n"
        "Complexity-routing proxy for OpenAI- and Anthropic-compatible agents.\n"
        "\n"
        "  -c, --config arg  Path to the TOML configuration.\n"
        "  -h, --help        Show help\n"
        "  -v, --version     Print version\n");
}

int main(int argc, char **argv) {
    const char *config_path = NULL;

    static const struct option long_options[] = {
        {"config", required_argument, NULL, 'c'},
        {"help", no_argument, NULL, 'h'},
        {"version", no_argument, NULL, 'v'},
        {NULL, 0, NULL, 0},
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "c:hv", long_options, NULL)) != -1) {
        switch (opt) {
            case 'c':
                config_path = optarg;
                break;
            case 'h':
                print_help();
                return 0;
            case 'v':
                printf("s1 0.1.0\n");
                return 0;
            default:
                fprintf(stderr, "Error: unknown option\n");
                return 1;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "Error: unexpected argument `%s`\n", argv[optind]);
        return 1;
    }
    if (config_path == NULL) {
        const char *env = getenv("S1_CONFIG");
        config_path = env != NULL && env[0] != '\0' ? env : "s1.toml";
    }

    s1_log_init_from_env();

    s1_config_result config;
    if (!s1_config_load(config_path, &config)) {
        fprintf(stderr, "Error: %s\n",
                config.error.message != NULL ? config.error.message : "cannot read config");
        s1_config_result_free(&config);
        return 1;
    }
    const s1_config *cfg = &config.value;

    char *threshold = fmt_double(cfg->decider.threshold);
    S1_LOG(S1_LOG_INFO, "tier=top url=%s model=%s api_key=%s", cfg->top.base_url, cfg->top.model,
           cfg->top.api_key != NULL ? "true" : "false");
    S1_LOG(S1_LOG_INFO, "tier=flash url=%s model=%s api_key=%s", cfg->flash.base_url,
           cfg->flash.model, cfg->flash.api_key != NULL ? "true" : "false");
    S1_LOG(S1_LOG_INFO, "decider=%s threshold=%s on_error=%s", cfg->decider.url,
           threshold != NULL ? threshold : "0.5", s1_on_error_str(cfg->decider.on_error));
    free(threshold);

    char *addr = s1_fmt("%s:%u", cfg->server.host, (unsigned)cfg->server.port);
    char *error = NULL;
    g_server = s1_server_start(cfg, cfg->server.host, cfg->server.port, &error);
    if (g_server == NULL) {
        fprintf(stderr, "Error: cannot listen on %s\n", addr != NULL ? addr : "");
        free(error);
        free(addr);
        s1_config_result_free(&config);
        return 1;
    }
    free(error);

    S1_LOG(S1_LOG_INFO, "listening on http://%s", addr != NULL ? addr : "");
    free(addr);

    if (pipe(g_pipe) != 0) {
        g_pipe[0] = -1;
        g_pipe[1] = -1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    pthread_t thread;
    if (pthread_create(&thread, NULL, watcher, NULL) != 0) {
        // Without a watcher the process would never shut down cleanly.
        s1_server_stop(g_server);
        g_server = NULL;
        s1_config_result_free(&config);
        return 1;
    }
    pthread_join(thread, NULL);

    s1_config_result_free(&config);
    return 0;
}
