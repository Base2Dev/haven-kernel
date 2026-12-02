#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "haven_types.h"

#define MAX_CLIENTS 32

static volatile sig_atomic_t g_running = 1;

static void handle_sigint(int sig) {
    (void)sig;
    g_running = 0;
}

static double wall_time_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            break;
        }
        sent += (size_t)n;
    }
}

static void broadcast_line(int *clients, size_t max_clients, const char *line) {
    size_t len = strlen(line);
    for (size_t i = 0; i < max_clients; i++) {
        if (clients[i] >= 0) {
            ssize_t n = send(clients[i], line, len, MSG_NOSIGNAL);
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                close(clients[i]);
                clients[i] = -1;
            }
        }
    }
}

static void send_initial_snapshot(int client_fd, unsigned long *seq) {
    char buf[2048];
    double t = wall_time_sec();
    (*seq)++;
    int n = snprintf(
        buf, sizeof(buf),
        "{\"t\":%.3f,\"seq\":%lu,\"type\":\"snapshot\",\"action\":\"state\","
        "\"algo\":\"rr\",\"quantum_ms\":100,\"switches\":4,"
        "\"avg_wait_ms\":45.0,\"avg_turnaround_ms\":310.0,\"avg_response_ms\":12.0,"
        "\"queue\":[4122,4123],"
        "\"jobs\":["
        "{\"pid\":4121,\"name\":\"cpu_burn\",\"prio\":2,\"state\":\"running\",\"cpu_ms\":180,"
        "\"runtime_ms\":220},"
        "{\"pid\":4122,\"name\":\"sort_job\",\"prio\":1,\"state\":\"ready\",\"cpu_ms\":95,"
        "\"runtime_ms\":200},"
        "{\"pid\":4123,\"name\":\"io_worker\",\"prio\":4,\"state\":\"ready\",\"cpu_ms\":40,"
        "\"runtime_ms\":180}"
        "],"
        "\"storage\":{\"used_pct\":61,\"quarantine_items\":2,\"quarantine_bytes\":4194304}}\n",
        t, *seq);
    if (n > 0) {
        send_all(client_fd, buf, (size_t)n);
    }
}

static void emit_step_event(int *clients, size_t max_clients, unsigned long step,
                            unsigned long *seq) {
    char buf[1024];
    double t = wall_time_sec();
    (*seq)++;

    switch (step % 8) {
    case 0:
        snprintf(buf, sizeof(buf),
                 "{\"t\":%.3f,\"seq\":%lu,\"type\":\"sched\",\"action\":\"preempt\","
                 "\"pid\":4121,\"algo\":\"rr\",\"queue\":[4122,4123,4121],"
                 "\"quantum_ms\":100,\"cpu_ms\":200,\"switches\":%lu}\n",
                 t, *seq, step + 5);
        break;
    case 1:
        snprintf(buf, sizeof(buf),
                 "{\"t\":%.3f,\"seq\":%lu,\"type\":\"sched\",\"action\":\"dispatch\","
                 "\"pid\":4122,\"algo\":\"rr\",\"queue\":[4123,4121],"
                 "\"quantum_ms\":100,\"cpu_ms\":105,\"switches\":%lu}\n",
                 t, *seq, step + 5);
        break;
    case 2:
        snprintf(buf, sizeof(buf),
                 "{\"t\":%.3f,\"seq\":%lu,\"type\":\"clean\",\"action\":\"scan_result\","
                 "\"path\":\"/home/u/Downloads/old_build.tmp\",\"category\":\"Temp\","
                 "\"bytes\":4194304,\"age\":\"2 weeks\",\"age_band\":\"1 to 4 weeks\","
                 "\"score\":92,\"tier\":\"SAFE\",\"reason\":\"Passed all safety checks\"}\n",
                 t, *seq);
        break;
    case 3:
        snprintf(
            buf, sizeof(buf),
            "{\"t\":%.3f,\"seq\":%lu,\"type\":\"clean\",\"action\":\"scan_result\","
            "\"path\":\"/home/u/Docs/report(1).pdf\",\"category\":\"Duplicate\","
            "\"bytes\":2202009,\"age\":\"3 days\",\"age_band\":\"1 to 6 days\","
            "\"score\":70,\"tier\":\"CAUTION\",\"reason\":\"Duplicate copy (oldest copy kept)\"}\n",
            t, *seq);
        break;
    case 4:
        snprintf(buf, sizeof(buf),
                 "{\"t\":%.3f,\"seq\":%lu,\"type\":\"sched\",\"action\":\"preempt\","
                 "\"pid\":4122,\"algo\":\"rr\",\"queue\":[4123,4121,4122],"
                 "\"quantum_ms\":100,\"cpu_ms\":195,\"switches\":%lu}\n",
                 t, *seq, step + 5);
        break;
    case 5:
        snprintf(buf, sizeof(buf),
                 "{\"t\":%.3f,\"seq\":%lu,\"type\":\"sched\",\"action\":\"dispatch\","
                 "\"pid\":4123,\"algo\":\"rr\",\"queue\":[4121,4122],"
                 "\"quantum_ms\":100,\"cpu_ms\":55,\"switches\":%lu}\n",
                 t, *seq, step + 5);
        break;
    case 6:
        snprintf(buf, sizeof(buf),
                 "{\"t\":%.3f,\"seq\":%lu,\"type\":\"fs\",\"action\":\"quarantine\","
                 "\"path\":\"/home/u/Downloads/old_build.tmp\",\"bytes\":4194304,"
                 "\"qid\":\"1732100012_old_build.tmp\"}\n",
                 t, *seq);
        break;
    default:
        snprintf(buf, sizeof(buf),
                 "{\"t\":%.3f,\"seq\":%lu,\"type\":\"sched\",\"action\":\"dispatch\","
                 "\"pid\":4121,\"algo\":\"rr\",\"queue\":[4122,4123],"
                 "\"quantum_ms\":100,\"cpu_ms\":280,\"switches\":%lu}\n",
                 t, *seq, step + 5);
        break;
    }

    printf("%s", buf);
    fflush(stdout);
    broadcast_line(clients, max_clients, buf);
}

int main(int argc, char **argv) {
    const char *sock_path = HAVEN_SOCK_PATH;
    int interval_ms = 500;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            interval_ms = atoi(argv[++i]);
            if (interval_ms < 50) {
                interval_ms = 50;
            }
        }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);

    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%.*s", (int)(sizeof(addr.sun_path) - 1),
             sock_path);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(srv);
        return 1;
    }
    if (listen(srv, 16) != 0) {
        perror("listen");
        close(srv);
        return 1;
    }

    int clients[MAX_CLIENTS];
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i] = -1;
    }

    unsigned long seq = 0;
    unsigned long step = 0;
    printf("[fake_events] listening on %s (interval=%d ms)\n", sock_path, interval_ms);

    while (g_running) {
        struct pollfd pfds[1 + MAX_CLIENTS];
        nfds_t nfds = 0;
        pfds[nfds].fd = srv;
        pfds[nfds].events = POLLIN;
        nfds++;

        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i] >= 0) {
                pfds[nfds].fd = clients[i];
                pfds[nfds].events = POLLIN;
                nfds++;
            }
        }

        int rc = poll(pfds, nfds, interval_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if ((pfds[0].revents & POLLIN) != 0) {
            int cfd = accept(srv, NULL, NULL);
            if (cfd >= 0) {
                int fl = fcntl(cfd, F_GETFL, 0);
                fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
                bool added = false;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i] < 0) {
                        clients[i] = cfd;
                        send_initial_snapshot(cfd, &seq);
                        added = true;
                        break;
                    }
                }
                if (!added) {
                    close(cfd);
                }
            }
        }

        for (nfds_t i = 1; i < nfds; i++) {
            if ((pfds[i].revents & (POLLHUP | POLLERR | POLLIN)) != 0) {
                char tmp[128];
                ssize_t r = recv(pfds[i].fd, tmp, sizeof(tmp), 0);
                if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    for (int k = 0; k < MAX_CLIENTS; k++) {
                        if (clients[k] == pfds[i].fd) {
                            close(clients[k]);
                            clients[k] = -1;
                            break;
                        }
                    }
                }
            }
        }

        if (rc == 0) {
            emit_step_event(clients, MAX_CLIENTS, step++, &seq);
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] >= 0) {
            close(clients[i]);
        }
    }
    close(srv);
    unlink(sock_path);
    return 0;
}
