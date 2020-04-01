/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4; fill-column: 100 -*- */
/*
 * This file is part of the LibreOffice project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

// A C99 wrapper, intended to be run as a Jenkins build step on POSIX systems, which makes sure that
// all (indirectly) spawned processes are killed when the build step is aborted.  (It would fail to
// kill processes that change process group, but the understanding is that no processes spawned
// during LibreOffice's build do that.)  It reacts to Jenkins' SIGTERM by sending SIGKILL to all
// processes in the spawned process group while making sure that Jenkins doesn't send SIGTERM to any
// of those processes.  See
// <https://lists.freedesktop.org/archives/libreoffice/2020-January/084139.html> "Re: How are
// Jenkins builds killed exactly?" for details.
//
// For simplicity, this wrapper expects exactly one argument, which it passes to system(3).

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t volatile group = 0; //HACK: assumes that pid_t fits the sig_atomic_t semantics

static void handler(int signal) {
    (void) signal;
    pid_t g = group;
    if (g != 0) {
        assert(g > 1);
            // non-negative as `pstree -al -...` would presumably be invalid, and not 1 as
            // kill(-1, ...)` would have special semantics
        //HACK: Neither `snprintf` nor `system` are async-signal-safe, but lets assume the use of
        // `snprintf` is harmless and the use of signal is fine as no other part of the process can
        // call `system` when this signal handler is called:
        char pstree[11 + 39 + 1];
            // strlen("pstree -al ") + upper bound for non-negative intmax_t + '\0';
            //HACK: lacking a compile-time constant for `floor(log10(INTMAX_MAX)) + 1`, assume
            // INTMAX_MAX <= 2^127 - 1 = 170141183460469231731687303715884105727 (i.e., 39 digits)
        int n = snprintf(pstree, sizeof pstree, "pstree -al %" PRIdMAX, (intmax_t) g);
        assert(n < sizeof pstree);
        (void) system(pstree); // ignore failure for any reason (e.g., no pstree in PATH)
        (void) kill(-g, SIGKILL);
            //HACK: ignore failure (and this can legitimately fail if the child has not yet been
            // moved into its own process group, or the process group is already gone)
    }
    _Exit(EXIT_FAILURE);
}

int main(int argc, char ** argv) {
    if (argc != 2) {
        (void) fprintf(stderr, "must be called with exactly one argument\n");
        return EXIT_FAILURE;
    }
    struct sigaction sa;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sa.sa_handler = &handler;
    if (sigaction(SIGINT, &sa, NULL) == -1) { // for killing with ctrl-C
        perror("sigaction");
        return EXIT_FAILURE;
    }
    if (sigaction(SIGTERM, &sa, NULL) == -1) { // for killing from Jenkins
        perror("sigaction");
        return EXIT_FAILURE;
    }
    pid_t ch = fork();
    if (ch == -1) {
        perror("fork");
        return EXIT_FAILURE;
    }
    if (ch == 0) { // child
        if (setpgid(0, 0) == -1) {
            perror("setpgid");
            return EXIT_FAILURE;
        }
        // If the child receives SIGINT or SIGTERM before they are set here (and thus calls
        // `handler`), that would be harmless:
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
    group = ch;
    if (setpgid(ch, ch) == -1) {
        perror("setpgid");
        return EXIT_FAILURE;
    }
    int stat;
    while (waitpid(ch, &stat, 0) == -1) {
        if (errno != EINTR) {
            perror("waitpid");
            return EXIT_FAILURE;
        }
    }
    //HACK: There is a race here when we send SIGKILL to the process group (in either `handler` or
    // below) and its ID has already been reused after we have waited for `ch` above.  But we need
    // to kill any leftover processes, so need to live with that race.  And as we have to live with
    // the race anyway, we can just as well send SIGKILL to the process group here to ensure no
    // spawned processes (at least those that didn't change process group) survive upon successful
    // execution, either:
    assert(ch > 1); // `kill(-1, ...)` would have special semantics
    (void) kill(-ch, SIGKILL);
        //HACK: ignore failure (and this can legitimately fail if the process group is already gone)
    return WIFEXITED(stat) && WEXITSTATUS(stat) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
