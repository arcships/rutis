// npm may forward a group TERM to its child. Move the waiting launcher out
// of that group and distinguish the original parent's forwards from signals
// sent directly to this launcher. The host keeps its terminal group.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

// Only the stable Node-API entry points used below; no Node headers needed.
#include <stddef.h>
typedef void *value;
typedef value (*callback)(void *, void *);
extern int napi_throw_error(void *, const char *, const char *);
extern int napi_create_int32(void *, int, value *);
extern int napi_create_function(void *, const char *, size_t, callback, void *, value *);
extern int napi_set_named_property(void *, value, const char *, value);

static volatile sig_atomic_t sender_fd;
static volatile sig_atomic_t original_parent;
static struct sigaction previous;

static void term(int sig, siginfo_t *info, void *context) {
    (void)sig;
    (void)context;
    int saved = errno;
    char path = info->si_pid == original_parent ? 'F' : 'T';
    (void)write(sender_fd, &path, 1);
    errno = saved;
}

static value restore(void *env, void *info) {
    (void)env;
    (void)info;
    sigaction(SIGTERM, &previous, NULL);
    close(sender_fd);
    return NULL;
}

value napi_register_module_v1(void *env, value exports) {
    int pair[2];
    original_parent = getppid();
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) goto fail;
    if (fcntl(pair[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(pair[1], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(pair[1], F_SETFL, O_NONBLOCK) < 0) goto close_pair;
    sender_fd = pair[1];
    struct sigaction action = {0};
    action.sa_sigaction = term;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, &previous) < 0) goto close_pair;
    if (getpgrp() != getpid() && setpgid(0, 0) != 0) goto undo;

    value fd, reset;
    if (napi_create_int32(env, pair[0], &fd) ||
        napi_set_named_property(env, exports, "fd", fd) ||
        napi_create_function(env, "restore", 7, restore, NULL, &reset) ||
        napi_set_named_property(env, exports, "restore", reset)) goto undo;
    return exports;

undo:
    sigaction(SIGTERM, &previous, NULL);
close_pair:
    close(pair[0]);
    close(pair[1]);
fail:
    napi_throw_error(env, NULL, "cannot initialize the npm signal forwarder");
    return NULL;
}
