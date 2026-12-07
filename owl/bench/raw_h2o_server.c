#include <arpa/inet.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <h2o.h>

#define PLAINTEXT_BODY "Hello, World!"
#define JSON_BODY "{\"message\":\"Hello, World!\"}"

// One loop, one context and one listener per thread, set up on the main
// thread and the first one run there -- the same shape owl::Server takes,
// so that the two differ only in what happens to a request.
struct worker {
    h2o_context_t ctx;
    h2o_accept_ctx_t accept_ctx;
};

static h2o_globalconf_t config;

static int on_req(h2o_handler_t *self, h2o_req_t *req) {
    (void)self;
    if (!h2o_memis(req->method.base, req->method.len, H2O_STRLIT("GET"))) return -1;

    const char *body;
    const char *ctype;
    size_t body_len;
    size_t ctype_len;
    if (h2o_memis(req->path_normalized.base, req->path_normalized.len, H2O_STRLIT("/plaintext"))) {
        body = PLAINTEXT_BODY;
        body_len = sizeof(PLAINTEXT_BODY) - 1;
        ctype = "text/plain; charset=utf-8";
        ctype_len = strlen(ctype);
    } else if (h2o_memis(req->path_normalized.base, req->path_normalized.len, H2O_STRLIT("/json"))) {
        body = JSON_BODY;
        body_len = sizeof(JSON_BODY) - 1;
        ctype = "application/json";
        ctype_len = sizeof("application/json") - 1;
    } else {
        return -1;
    }

    static h2o_generator_t generator = {NULL, NULL};
    req->res.status = 200;
    req->res.reason = "OK";
    req->res.content_length = body_len;
    h2o_add_header(&req->pool, &req->res.headers, H2O_TOKEN_CONTENT_TYPE, NULL, ctype, ctype_len);
    h2o_start_response(req, &generator);
    h2o_iovec_t buf = h2o_iovec_init(body, body_len);
    h2o_send(req, &buf, 1, H2O_SEND_STATE_FINAL);
    return 0;
}

static void on_accept(h2o_socket_t *listener, const char *err) {
    if (err != NULL) return;
    struct worker *w = (struct worker *)listener->data;
    h2o_socket_t *sock = h2o_evloop_socket_accept(listener);
    if (sock == NULL) return;
    h2o_accept(&w->accept_ctx, sock);
}

static int open_listener(const uint16_t port, const unsigned threads) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    const int on = 1;
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0) return -1;
#ifdef SO_REUSEPORT
    if (threads > 1 && setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0) return -1;
#else
    if (threads > 1) return -1;
#endif
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, SOMAXCONN) != 0) return -1;
    return fd;
}

static void *serve(void *arg) {
    struct worker *w = (struct worker *)arg;
    for (;;) h2o_evloop_run(w->ctx.loop, INT32_MAX);
    return NULL;
}

int main(int argc, char **argv) {
    const uint16_t port = argc > 1 ? (uint16_t)atoi(argv[1]) : 8081;
    const unsigned threads = argc > 2 && atoi(argv[2]) > 0 ? (unsigned)atoi(argv[2]) : 1;

    signal(SIGPIPE, SIG_IGN);

    h2o_config_init(&config);
    h2o_hostconf_t *host = h2o_config_register_host(&config, h2o_iovec_init(H2O_STRLIT("default")), 65535);
    h2o_pathconf_t *pathconf = h2o_config_register_path(host, "/", 0);
    h2o_handler_t *handler = h2o_create_handler(pathconf, sizeof(*handler));
    handler->on_req = on_req;

    struct worker *workers = (struct worker *)calloc(threads, sizeof(*workers));
    if (workers == NULL) return 1;
    for (unsigned i = 0; i < threads; ++i) {
        struct worker *w = &workers[i];
        h2o_context_init(&w->ctx, h2o_evloop_create(), &config);
        w->accept_ctx.ctx = &w->ctx;
        w->accept_ctx.hosts = config.hosts;

        const int fd = open_listener(port, threads);
        if (fd < 0) {
            perror("listen");
            return 1;
        }
        h2o_socket_t *listener = h2o_evloop_socket_create(w->ctx.loop, fd, H2O_SOCKET_FLAG_DONT_READ);
        listener->data = w;
        h2o_socket_read_start(listener, on_accept);
    }

    printf("raw-h2o listening on http://0.0.0.0:%u with %u thread(s) (/plaintext, /json)\n", port, threads);
    fflush(stdout);
    for (unsigned i = 1; i < threads; ++i) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, serve, &workers[i]) != 0) {
            perror("pthread_create");
            return 1;
        }
    }
    serve(&workers[0]);
}
