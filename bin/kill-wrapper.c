/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4; fill-column: 100 -*- */
/*
 * This file was originally part of the LibreOffice project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

// A C11 wrapper, intended to be run as a Jenkins build step on POSIX systems, which makes sure that
// all (indirectly) spawned processes are killed when the build step is aborted, either because
// Jenkins aborts it or because this wrapper itself notes that there is no stdout/-err output from
// the given command in a given time-out interval.  (It would fail to kill processes that change
// process group, but the understanding is that no processes spawned during LibreOffice's build do
// that.)  It reacts to Jenkins' SIGTERM by sending SIGKILL to all processes in the spawned process
// group while making sure that Jenkins doesn't send SIGTERM to any of those processes.  See
// <https://lists.freedesktop.org/archives/libreoffice/2020-January/084139.html> "Re: How are
// Jenkins builds killed exactly?" for details.
//
// For simplicity, this wrapper expects the command as one argument, which it passes to system(3).
//
// The wrapper waits until the process it spawns with system(3) has terminated and until no process
// has the stdout and stderr pipes that the wrapper passed to the spawned process open for writing.

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static long timeout = 0;
static char * command;
static char argument[39 + 1];
    // HACK: lacking a compile-time constant for `floor(log10(INTMAX_MAX)) + 1`, assume
    // INTMAX_MAX <= 2^127 - 1 = 170141183460469231731687303715884105727 (i.e., 39 digits)

// Allocate the `command` buffer for the execl(3) call in `terminate` (potentially called in a
// signal handler, so keep these computations out of it) executing a program found next to this
// program:
static void init_command(char const * argv0) {
    char const * p = getenv("LODE_HOME");
    size_t n;
    size_t slash;
    size_t off;
    if (p == NULL) {
        // Assume that the contents of `argv0` is good enough to construct a pathname that can be
        // passed to execl(3):
        p = argv0;
        char const * p2 = p == NULL ? NULL : strrchr(p, '/');
        n = p2 == NULL ? 0 : p2 + 1 - p;
        slash = 0;
        off = 4; // i.e., the "bin/" prefix of "bin/tree-info "
    } else {
        n = strlen(p);
        slash = (n != 0 && p[n - 1] != '/' ? 1 : 0);
        off = 0;
    }
    // Size of `command` is `n` plus `slash` plus `strlen("bin/tree-info")` (minus `off`) plus
    // terminating NUL:
    if (n > SIZE_MAX - (slash + (13 - off) + 1)) {
        (void) fprintf(stderr, "command buffer too large\n");
        exit(EXIT_FAILURE);
    }
    command = malloc(n + slash + (13 - off) + 1);
    if (command == NULL) {
        perror("kill-wrapper malloc");
        exit(EXIT_FAILURE);
    }
    memcpy(command, p, n);
    if (slash == 1) {
        command[n] = '/';
    }
    memcpy(command + n + slash, (char const *)"bin/tree-info" + off, (13 - off) + 1);
}

// Insist on blocking semantics for a descriptor we did not create.  We relay
// the whole build's output through stdout, and if whoever invoked us left it
// non-blocking, a write can fail with EAGAIN once the reader falls behind.
// That is backpressure, not an error: a blocking write is precisely what
// throttles the build to the rate the consumer can absorb.
static void insist_blocking(int fd) {
    int fl = fcntl(fd, F_GETFL);
    if (fl == -1) {
        perror("kill-wrapper fcntl F_GETFL"); // best effort
        return;
    }
    if ((fl & O_NONBLOCK) != 0 && fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) == -1) {
        perror("kill-wrapper fcntl F_SETFL"); // best effort
    }
}

static void write_err(char const * message) {
    (void) write(2, message, strlen(message)); // best effort
}

static void terminate(pid_t group, int info, int status) {
    if (group != 0) {
        assert(group > 1);
            // non-negative as `pstree -al -...` would presumably be invalid, and not 1 as
            // `kill(-1, ...)` would have special semantics
        if (info) {
            static atomic_flag volatile already = ATOMIC_FLAG_INIT;
            if (!atomic_flag_test_and_set(&already)) {
                pid_t ch;
                // `fork` is no longer async-signal-safe in POSIX.1-2024, but the new `_Fork` is:
#if _POSIX_VERSION >= 202405L
                ch = _Fork();
#else
                ch = fork();
#endif
                if (ch == -1) {
                    write_err("kill-wrapper tree-info _Fork failed\n");
                    if (status == EXIT_SUCCESS) {
                        status = EXIT_FAILURE;
                    }
                    goto failure;
                }
                if (ch == 0) { // child
                    if (setpgid(0, group) == -1) {
                        write_err("kill-wrapper tree-info setpgid failed\n");
                        _Exit(EXIT_FAILURE);
                    }
                    execl(command, command, argument, (char *) NULL);
                    write_err("kill-wrapper tree-info execl failed\n");
                    _Exit(EXIT_FAILURE);
                }
                alarm(timeout);
                while (waitpid(ch, NULL, 0) == -1) {
                    if (errno != EINTR) {
                        write_err("kill-wrapper tree-info waitid failed\n");
                        if (status == EXIT_SUCCESS) {
                            status = EXIT_FAILURE;
                        }
                        goto failure;
                    }
                }
            }
        }
    failure:
        if (kill(-group, SIGKILL) == -1) {
            write_err("kill-wrapper kill failed\n"); // declare defeat
        }
    }
    _Exit(status);
}

static pid_t volatile group = 0; //HACK: assumes that pid_t fits the sig_atomic_t semantics

static void terminate_handler(int signal) {
    terminate(group, signal != SIGINT, EXIT_FAILURE);
}

int main(int argc, char ** argv) {
    if (argc < 2 || argc > 3) {
        (void) fprintf(
            stderr,
            "must be called with one or two arguments, command and optional timeout (in\n"
                "seconds)\n");
        return EXIT_FAILURE;
    }
    // Let an implicit or explicit timeout value of zero denote no timeout:
    if (argc == 3) {
        char * end;
        timeout = strtol(argv[2], &end, 10);
        if (*argv[2] == '\0' || *end != '\0' || timeout < 0 || timeout > INT_MAX) {
            (void) fprintf(stderr, "timeout argument must be a non-negative number of seconds\n");
            return EXIT_FAILURE;
        }
    }
    init_command(argv[0]);
    insist_blocking(1);
    insist_blocking(2);
    struct sigaction sa;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sa.sa_handler = &terminate_handler;
    if (sigaction(SIGINT, &sa, NULL) == -1) { // for killing with ctrl-C
        perror("kill-wrapper sigaction");
        return EXIT_FAILURE;
    }
    if (sigaction(SIGTERM, &sa, NULL) == -1) { // for killing from Jenkins
        perror("kill-wrapper sigaction");
        return EXIT_FAILURE;
    }
    int stdout_fds[2];
    if (pipe(stdout_fds) == -1) {
        perror("kill-wrapper pipe");
        return EXIT_FAILURE;
    }
    int block_fds[2];
    if (pipe(block_fds) == -1) {
        perror("kill-wrapper pipe");
        return EXIT_FAILURE;
    }
    pid_t ch = fork();
    if (ch == -1) {
        perror("kill-wrapper fork");
        return EXIT_FAILURE;
    }
    if (ch == 0) { // child
        // If the child receives SIGINT or SIGTERM before they are set here (and thus calls
        // `terminate_handler`), that would be harmless:
        sa.sa_handler = SIG_DFL;
        if (sigaction(SIGINT, &sa, NULL) == -1) {
            perror("kill-wrapper child sigaction");
            return EXIT_FAILURE;
        }
        // Ignore SIGTERM because when Jenkins sends SIGTERM to the parent process (which it
        // identified via BUILD_ID), it will also send SIGTERM to any direct child process (which it
        // identifies via its ppid):
        sa.sa_handler = SIG_IGN;
        if (sigaction(SIGTERM, &sa, NULL) == -1) {
            perror("kill-wrapper child sigaction");
            return EXIT_FAILURE;
        }
        if (unsetenv("BUILD_ID") == -1) {
            perror("kill-wrapper child unsetenv");
            return EXIT_FAILURE;
        }
        if (close(stdout_fds[0]) == -1) {
            perror("kill-wrapper child close");
            return EXIT_FAILURE;
        }
        // For simplicity, we send both the child's stdout and stderr to the parent's stdout:
        if (dup2(stdout_fds[1], 1) == -1) {
            perror("kill-wrapper child dup2");
            return EXIT_FAILURE;
        }
        if (dup2(stdout_fds[1], 2) == -1) {
            perror("kill-wrapper child dup2");
            return EXIT_FAILURE;
        }
        if (close(block_fds[1]) == -1) {
            perror("kill-wrapper child close");
            return EXIT_FAILURE;
        }
        char buf;
        ssize_t n = read(block_fds[0], &buf, 1);
        if (n != 1) {
            perror("kill-wrapper child read");
            return EXIT_FAILURE;
        }
        if (close(block_fds[0]) == -1) {
            perror("kill-wrapper child close");
            return EXIT_FAILURE;
        }
        // Do not directly execute in this process, to make sure it keeps ignoring SIGTERM (see
        // above):
        assert(argv[1] != NULL); // `system(NULL)` would have special semantics
        int stat = system(argv[1]);
        if (stat == -1) {
            perror("kill-wrapper child system");
            return EXIT_FAILURE;
        }
        return WIFEXITED(stat) ? WEXITSTATUS(stat) : EXIT_FAILURE;
    }
    if (setpgid(ch, ch) == -1) {
        perror("kill-wrapper setpgid");
        if (kill(ch, SIGKILL) == -1) {
            perror("kill-wrapper kill"); // declare defeat
        }
        return EXIT_FAILURE;
    }
    int n = snprintf(argument, 39 + 1, "%" PRIdMAX, (intmax_t) ch);
    assert(n < 39 + 1);
    group = ch;
    // Block the child from spawning further processes until the parent has successfully set up the
    // process group kill facility now:
    char buf = 0;
    if (write(block_fds[1], &buf, 1) != 1) {
        perror("kill-wrapper write");
        if (kill(ch, SIGKILL) == -1) {
            perror("kill-wrapper kill"); // declare defeat
        }
        return EXIT_FAILURE;
    }
    int info = 1;
    int status = EXIT_FAILURE;
    if (close(block_fds[0]) == -1) {
        perror("kill-wrapper close");
        goto failure;
    }
    if (close(block_fds[1]) == -1) {
        perror("kill-wrapper close");
        goto failure;
    }
    if (close(stdout_fds[1]) == -1) {
        perror("kill-wrapper close");
        goto failure;
    }
    sa.sa_handler = &terminate_handler;
    sa.sa_flags = SA_NODEFER;
    if (sigaction(SIGALRM, &sa, NULL) == -1) {
        perror("kill-wrapper sigaction");
        goto failure;
    }
    for (;;) {
        alarm(timeout);
        char buf[1024];
        ssize_t n = read(stdout_fds[0], buf, sizeof (buf));
        alarm(0);
        if (n == -1) {
            if (errno != EINTR) {
                perror("kill-wrapper read");
                goto failure;
            }
            n = 0;
        } else if (n == 0) {
            break;;
        }
        assert(n >= 0);
        char const * p = buf;
        while (n != 0) {
            ssize_t n2 = write(1, p, n);
            if (n2 == -1) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    // Should not happen now that we insist on blocking mode, but
                    // the flag lives on the shared open file description and so
                    // can be set behind our back.  Wait for room rather than
                    // losing output; keep the no-output watchdog armed so a
                    // reader that never drains is still caught.
                    struct pollfd pfd;
                    pfd.fd = 1;
                    pfd.events = POLLOUT;
                    pfd.revents = 0;
                    alarm(timeout);
                    (void) poll(&pfd, 1, -1);
                    alarm(0);
                    n2 = 0;
                } else if (errno == EINTR) {
                    n2 = 0;
                } else {
                    perror("kill-wrapper write");
                    goto failure;
                }
            }
            assert(n2 >= 0);
            assert(n2 <= n);
            p += n2;
            n -= n2;
        }
    }
    alarm(timeout);
    siginfo_t stat;
    // Use `WNOWAIT` to avoid the process group ID potentially getting reused before it is used in
    // the `kill` in `terminate` (and the resulting zombie will automatically be cleaned up when
    // this process terminates):
    while (waitid(P_PID, ch, &stat, WEXITED | WNOWAIT) == -1) {
        if (errno != EINTR) {
            perror("kill-wrapper waitid");
            goto failure;
        }
    }
    if (stat.si_code == CLD_EXITED) {
        info = 0;
        status = stat.si_status;
    }
    // Always send SIGKILL to the process group to ensure no spawned processes (at least those that
    // didn't change process group) survive even upon successful execution:
failure:
    terminate(ch, info, status);
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
