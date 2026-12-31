#include "host/tr_host_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int tr_prompt_dialog(int argc, char **argv) {
    if (argc != 2 && argc != 4) return 1;
    alarm(argc == 2 ? 3 : 60);
    void *gtk = dlopen("libgtk-3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!gtk) return 1;
    int (*init)(int *, char ***) = dlsym(gtk, "gtk_init_check");
    void *(*create)(void *, int, int, int, const char *, ...) = dlsym(gtk, "gtk_message_dialog_new");
    void (*title)(void *, const char *) = dlsym(gtk, "gtk_window_set_title");
    void (*position)(void *, int) = dlsym(gtk, "gtk_window_set_position");
    void (*details)(void *, const char *, ...) = dlsym(gtk, "gtk_message_dialog_format_secondary_text");
    void (*buttons)(void *, const char *, ...) = dlsym(gtk, "gtk_dialog_add_buttons");
    void *(*button)(void *, int) = dlsym(gtk, "gtk_dialog_get_widget_for_response");
    void *(*style)(void *) = dlsym(gtk, "gtk_widget_get_style_context");
    void (*add_class)(void *, const char *) = dlsym(gtk, "gtk_style_context_add_class");
    void (*show)(void *) = dlsym(gtk, "gtk_widget_show_all");
    int (*run)(void *) = dlsym(gtk, "gtk_dialog_run");
    if (!init || !create || !title || !position || !details || !buttons || !button ||
        !style || !add_class || !show || !run || !init(NULL, NULL)) return 1;
    if (argc == 2) return 0;
    void *dialog = create(NULL, 0, 2, 0, "Allow \"%s\" to control this computer?", argv[2]);
    title(dialog, "TailRemote");
    position(dialog, 1);
    details(dialog, "IP: %s\nDenying blocks this IP until TailRemote restarts.", argv[3]);
    buttons(dialog, "Allow Once", TR_PROMPT_ONCE, "Always Trust", TR_PROMPT_TRUST,
            "Deny", TR_PROMPT_DENY, NULL);
    add_class(style(button(dialog, TR_PROMPT_ONCE)), "suggested-action");
    add_class(style(button(dialog, TR_PROMPT_DENY)), "destructive-action");
    show(dialog);
    if (write(STDOUT_FILENO, "1", 1) != 1) return 1;
    int result = run(dialog);
    return result < 0 ? 1 : result;
}

static pid_t launch(char **args, int output) {
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return -1;
    pid_t pid = -1;
    int rc = output ? posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO) : 0;
    if (!rc) rc = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
    if (!rc) rc = posix_spawn(&pid, "/proc/self/exe", &actions, NULL, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    return rc ? -1 : pid;
}

bool tr_prompt_available(void) {
    const char *wl = getenv("WAYLAND_DISPLAY"), *x = getenv("DISPLAY");
    if ((!wl || !*wl) && (!x || !*x)) return false;
    char *args[] = { "tailremote", "--pair-dialog", NULL };
    pid_t pid = launch(args, 0);
    if (pid < 0) return false;
    int status;
    return TEMP_FAILURE_RETRY(waitpid(pid, &status, 0)) == pid &&
           WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool prompt_ready(int fd) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    uint64_t deadline = tr_host_now_ms() + 3000;
    for (;;) {
        uint64_t now = tr_host_now_ms();
        if (now >= deadline) return false;
        int rc = poll(&pfd, 1, (int)(deadline - now));
        if (rc < 0 && errno == EINTR) continue;
        char byte;
        return rc > 0 && TEMP_FAILURE_RETRY(read(fd, &byte, 1)) == 1 && byte == '1';
    }
}

pid_t tr_prompt_open(const char *name, const char *ip) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC)) return -1;
    char *args[] = { "tailremote", "--pair-dialog", (char *)name, (char *)ip, NULL };
    pid_t pid = launch(args, fds[1]);
    close(fds[1]);
    if (pid > 0 && !prompt_ready(fds[0])) {
        kill(pid, SIGKILL);
        TEMP_FAILURE_RETRY(waitpid(pid, NULL, 0));
        pid = -1;
    }
    close(fds[0]);
    return pid;
}
