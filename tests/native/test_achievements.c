// [XCDE] Recomp Achievements bridge (runtime/hle/achievements.c) against a stand-in RecompLauncher channel: the award
// event names, the messages a session sends (hello, event, save_loaded, casual once), the launcher's "quiet", and that
// nothing happens without RL_SESSION. Linux only (a Unix socket, as the launcher uses on Linux).
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../runtime/hle/achievements.h"
#include "../../third_party/rl_achievements/sdk/include/rl_achievements.h"

void rt_logf(const char *fmt, ...) { (void)fmt; }

static char g_received[16384];
static size_t g_received_n;
static int g_peer = -1;

static void *serve(void *arg) {
    int listener = *(int *)arg;
    g_peer = accept(listener, NULL, NULL);
    assert(g_peer >= 0);
    const char *quiet = "{\"t\":\"quiet\"}\n";
    assert(write(g_peer, quiet, strlen(quiet)) == (ssize_t)strlen(quiet));
    return NULL;
}

static void read_until(const char *needle) {
    for (int tries = 0; tries < 200 && !strstr(g_received, needle); tries++) {
        ssize_t n = recv(g_peer, g_received + g_received_n, sizeof g_received - 1 - g_received_n, MSG_DONTWAIT);
        if (n > 0) g_received_n += (size_t)n, g_received[g_received_n] = 0;
        else usleep(5000);
    }
    if (!strstr(g_received, needle)) { fprintf(stderr, "missing %s in:\n%s\n", needle, g_received); abort(); }
}

static int count(const char *needle) {
    int n = 0;
    for (const char *p = g_received; (p = strstr(p, needle)); p++) n++;
    return n;
}

static void test_names(void) {
    char name[32];
    assert(xcde_award_event_name(1, name, sizeof name) && !strcmp(name, "award_1"));
    assert(xcde_award_event_name(200, name, sizeof name) && !strcmp(name, "award_200"));
    assert(!xcde_award_event_name(0, name, sizeof name) && !name[0]);
    assert(!xcde_award_event_name(201, name, sizeof name) && !name[0]);
    assert(!xcde_award_event_name(17, name, 4) && !name[0]);  // (too small: never a cut name)
}

static void test_without_launcher(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        unsetenv("RL_SESSION");
        xcde_achievements_init();
        Cpu c = {0};
        c.x[19] = 5;
        xcde_award_unlocked(&c);
        xcde_achievements_save_loaded();
        xcde_achievements_cheats(true);
        xcde_achievements_frame();
        _exit(rl_ach_connected() ? 1 : 0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_session(void) {
    char path[108];
    snprintf(path, sizeof path, "/tmp/monado-rl-test-%d.sock", (int)getpid());
    unlink(path);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&sa, sizeof sa) == 0 && listen(listener, 1) == 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, serve, &listener) == 0);
    setenv("RL_SESSION", path, 1);
    unsetenv("XCDE_INPUT_REPLAY");

    xcde_achievements_cheats(false);  // (settings published before the game connects: nothing to send)
    xcde_achievements_init();
    pthread_join(thread, NULL);
    assert(rl_ach_connected());
    read_until("\"t\":\"hello\"");
    assert(strstr(g_received, "\"game\":\"monado-fix-portable\""));
    assert(strstr(g_received, "\"memory\":false"));
    assert(!strstr(g_received, "\"casual\""));

    for (int i = 0; i < 20 && !rl_ach_quiet_toasts(); i++) { xcde_achievements_frame(); usleep(5000); }
    assert(rl_ach_quiet_toasts());

    Cpu c = {0};
    c.x[19] = 0xabcd0000u | 17u;  // (only the low 16 bits are the id, as the native setter's `and w2, w1, #0xffff`)
    xcde_award_unlocked(&c);
    read_until("\"name\":\"award_17\"");
    c.x[19] = 0;  // (outside the table: not sent)
    xcde_award_unlocked(&c);

    xcde_achievements_save_loaded();
    read_until("\"t\":\"save_loaded\"");

    xcde_achievements_cheats(true);
    xcde_achievements_cheats(true);  // (a session is marked once)
    read_until("\"reason\":\"cheats\"");
    c.x[19] = 200;
    xcde_award_unlocked(&c);
    read_until("\"name\":\"award_200\"");
    assert(count("\"t\":\"casual\"") == 1);
    assert(count("\"t\":\"event\"") == 2);
    assert(!strstr(g_received, "award_0"));

    close(g_peer);
    close(listener);
    unlink(path);
}

int main(void) {
    test_names();
    test_without_launcher();
    test_session();
    puts("test_achievements: ok");
    return 0;
}
