/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4; fill-column: 100 -*- */
/*
 * This file is part of the LibreOffice project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

// A C99 wrapper, intended to be run as a Jenkins build step on POSIX systems, which makes sure that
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

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static char * command;
static char * command_tail;

// Allocate the `command` buffer for the `system` call in `terminate` (potentially called in a
// signal handler, so keep these computatins out of it) executing a program found next to this
// program:
static void init_command() {
    char * p = getenv("LODE_HOME");
    if (p == NULL) {
        (void) fprintf(stderr, "LODE_HOME environment variable not set\n");
        exit(EXIT_FAILURE);
    }
    size_t n = strlen(p);
    size_t slash = (n != 0 && p[n - 1] != '/' ? 1 : 0);
    // Size of `command` is `n` plus `slash` plus `strlen("bin/tree-info ")` plus upper bound for
    // non-negative `intmax_t` plus terminating NUL (HACK: lacking a compile-time constant for
    // `floor(log10(INTMAX_MAX)) + 1`, assume
    // INTMAX_MAX <= 2^127 - 1 = 170141183460469231731687303715884105727 (i.e., 39 digits):
    if (n > SIZE_MAX - (slash + 14 + 39 + 1)) {
        (void) fprintf(stderr, "command buffer too large\n");
        exit(EXIT_FAILURE);
    }
    command = malloc(n);
    if (command == NULL) {
        perror("malloc");
        exit(EXIT_FAILURE);
    }
    memcpy(command, p, n);
    if (slash == 1) {
        command[n] = '/';
    }
    memcpy(command + n + slash, "bin/tree-info ", 14);
    command_tail = command + n + slash + 14;
}

static void terminate(pid_t group, int failed) {
    if (group != 0) {
        assert(group > 1);
            // non-negative as `pstree -al -...` would presumably be invalid, and not 1 as
            // kill(-1, ...)` would have special semantics
        if (failed) {
            //HACK: Neither `snprintf` nor `system` are async-signal-safe (when `terminate` is
            // called from `terminate_handler`), but lets assume the use of `snprintf` is harmless
            // and the use of `system` is fine as no other part of the process can call `system`
            // when this signal handler is called:
            int n = snprintf(command_tail, 39 + 1, "%" PRIdMAX, (intmax_t) group);
            assert(n < 39 + 1);
            (void) system(command); // ignore failure for any reason
        }
        (void) kill(-group, SIGKILL);
            //HACK: ignore failure (and this can legitimately fail if the child has not yet been
            // moved into its own process group, or the process group is already gone)
    }
    _Exit(failed ? EXIT_FAILURE : EXIT_SUCCESS);
}

static pid_t volatile group = 0; //HACK: assumes that pid_t fits the sig_atomic_t semantics

static void terminate_handler(int signal) {
    (void) signal;
    terminate(group, 1);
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
    long timeout = 0;
    if (argc == 3) {
        char * end;
        timeout = strtol(argv[2], &end, 10);
        if (*argv[2] == '\0' || *end != '\0' || timeout < 0 || timeout > INT_MAX) {
            (void) fprintf(stderr, "timeout argument must be a non-negative number of seconds\n");
            return EXIT_FAILURE;
        }
    }
    init_command();
    struct sigaction sa;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sa.sa_handler = &terminate_handler;
    if (sigaction(SIGINT, &sa, NULL) == -1) { // for killing with ctrl-C
        perror("sigaction");
        return EXIT_FAILURE;
    }
    if (sigaction(SIGTERM, &sa, NULL) == -1) { // for killing from Jenkins
        perror("sigaction");
        return EXIT_FAILURE;
    }
    int stdout_fds[2];
    if (pipe(stdout_fds) == -1) {
        perror("pipe");
        return EXIT_FAILURE;
    }
    int block_fds[2];
    if (pipe(block_fds) == -1) {
        perror("pipe");
        return EXIT_FAILURE;
    }
    pid_t ch = fork();
    if (ch == -1) {
        perror("fork");
        return EXIT_FAILURE;
    }
    if (ch == 0) { // child
        // If the child receives SIGINT or SIGTERM before they are set here (and thus calls
        // `terminate_handler`), that would be harmless:
        sa.sa_handler = SIG_DFL;
        if (sigaction(SIGINT, &sa, NULL) == -1) {
            perror("sigaction");
            return EXIT_FAILURE;
        }
        // Ignore SIGTERM because when Jenkins sends SIGTERM to the parent process (which it
        // identified via BUILD_ID), it will also send SIGTERM to any direct child process (which it
        // identifies via its ppid):
        sa.sa_handler = SIG_IGN;
        if (sigaction(SIGTERM, &sa, NULL) == -1) {
            perror("sigaction");
            return EXIT_FAILURE;
        }
        if (unsetenv("BUILD_ID") == -1) {
            perror("unsetenv");
            return EXIT_FAILURE;
        }
        if (close(stdout_fds[0]) == -1) {
            perror("close");
            return EXIT_FAILURE;
        }
        // For simplicity, we send both the child's stdout and stderr to the parent' stdout:
        if (dup2(stdout_fds[1], 1) == -1) {
            perror("dup2");
            return EXIT_FAILURE;
        }
        if (dup2(stdout_fds[1], 2) == -1) {
            perror("dup2");
            return EXIT_FAILURE;
        }
        if (close(block_fds[1]) == -1) {
            perror("close");
            return EXIT_FAILURE;
        }
        char buf;
        ssize_t n = read(block_fds[0], &buf, 1);
        if (n == -1) {
            perror("read");
            return EXIT_FAILURE;
        }
        assert(n == 0);
        if (close(block_fds[0]) == -1) {
            perror("close");
            return EXIT_FAILURE;
        }
        // Do not directly execute in this process, to make sure it keeps ignoring SIGTERM (see
        // above):
        assert(argv[1] != NULL); // `system(NULL)` would have special semantics
        int stat = system(argv[1]);
        if (stat == -1) {
            perror("system");
            return EXIT_FAILURE;
        }
        return WIFEXITED(stat) && WEXITSTATUS(stat) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (setpgid(ch, ch) == -1) {
        perror("setpgid");
        (void) kill(ch, SIGKILL); //HACK: ignore failure
        return EXIT_FAILURE;
    }
    group = ch;
    // Block the child from spawning further processes until the parent has successfully set up the
    // process group kill facility now:
    if (close(block_fds[1]) == -1) {
        perror("close");
        (void) kill(ch, SIGKILL); //HACK: ignore failure
        return EXIT_FAILURE;
    }
    int failed = 0;
    if (close(block_fds[0]) == -1) {
        perror("close");
        failed = 1;
        goto failure;
    }
    if (close(stdout_fds[1]) == -1) {
        perror("close");
        failed = 1;
        goto failure;
    }
    sa.sa_handler = &terminate_handler;
    if (sigaction(SIGALRM, &sa, NULL) == -1) {
        perror("sigaction");
        failed = 1;
        goto failure;
    }
    for (;;) {
        alarm(timeout);
        char buf[1024];
        ssize_t n = read(stdout_fds[0], buf, sizeof (buf));
        alarm(0);
        if (n == -1) {
            if (errno != EINTR) {
                perror("read");
                failed = 1;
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
                if (errno != EINTR) {
                    perror("write");
                    failed = 1;
                    goto failure;
                }
                n2 = 0;
            }
            assert(n2 >= 0);
            assert(n2 <= n);
            p += n2;
            n -= n2;
        }
    }
    alarm(timeout);
    int stat;
    while (waitpid(ch, &stat, 0) == -1) {
        if (errno != EINTR) {
            perror("waitpid");
            failed = 1;
            goto failure;
        }
    }
    if (!WIFEXITED(stat) || WEXITSTATUS(stat) != 0) {
        failed = 1;
    }
    //HACK: There is a race here when we send SIGKILL to the process group (in either
    // `terminate_handler` or below) and its ID has already been reused after we have waited for
    // `ch` above.  But we need to kill any leftover processes, so need to live with that race.  And
    // as we have to live with the race anyway, we can just as well send SIGKILL to the process
    // group here to ensure no spawned processes (at least those that didn't change process group)
    // survive upon successful execution, either:
failure:
    terminate(ch, failed);
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
