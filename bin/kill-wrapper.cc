/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4; fill-column: 100 -*- */
/*
 * This file was originally part of the LibreOffice project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

// A C++23 wrapper, intended to be run as a Jenkins build step on POSIX systems, which makes sure
// that
// all (indirectly) spawned processes are killed when the build step is aborted, either because
// Jenkins aborts it or because this wrapper itself notes that there is no stdout/-err output from
// the given command in a given time-out interval.  (On Linux, it also kills processes that change
// process group, as it makes itself a child subreaper.  Elsewhere, or if /proc does not list the
// children of a process, it fails to kill them.)
// It reacts to Jenkins' SIGTERM by sending SIGKILL to all processes in the spawned process
// group.  Those processes inherit an ignored SIGTERM, so that the SIGTERM that Jenkins also sends
// to each of them does not end them before that (unless they handle or reset SIGTERM themselves).
// See
// <https://lists.freedesktop.org/archives/libreoffice/2020-January/084139.html> "Re: How are
// Jenkins builds killed exactly?" for the background (though its account of how Jenkins finds the
// processes looks somewhat mistaken).
//
// For simplicity, this wrapper expects the command as one argument, which it passes to system(3).
//
// The wrapper waits until the process it spawns with system(3) has terminated and until no process
// has the stdout and stderr pipes that the wrapper passed to the spawned process open for writing.

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <concepts>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined __linux__
#include <sys/prctl.h>
#endif

static unsigned timeout = 0;
static char const * command;
static char argument[std::numeric_limits<pid_t>::digits10 + 1 + 1];

// Allocate the `command` buffer for the execl(3) call in `terminate` (potentially called in a
// signal handler, so keep these computations out of it) executing a program found next to this
// program:
static void init_command(char const * argv0) {
    auto const p = std::getenv("LODE_HOME");
    std::string path;
    if (p == nullptr) {
        // Assume that the contents of `argv0` is good enough to construct a pathname that can be
        // passed to execl(3):
        auto const p2 = argv0 == nullptr ? nullptr : std::strrchr(argv0, '/');
        if (p2 != nullptr) {
            path.assign(argv0, p2 + 1);
        }
        path += "tree-info";
    } else {
        path = p;
        if (!path.empty() && path.back() != '/') {
            path += '/';
        }
        path += "bin/tree-info";
    }
    // Leak the string (as `terminate` can still read `command` in a signal handler while exit(3)
    // runs the static destructors):
    command = (new std::string(std::move(path)))->c_str();
}

static void write_err(char const * message) {
    (void) write(2, message, std::strlen(message)); // best effort
}

#if defined __linux__

static_assert(std::atomic<bool>::is_always_lock_free);
static std::atomic<bool> subreaper = false;

// The /proc file that lists the children of this process, and the children that it already had
// before it forked the command (both leaked, as signal handlers can still read them while exit(3)
// runs the static destructors):
static char const * children_file;
static std::vector<pid_t> & inherited = *new std::vector<pid_t>;

// Call f for each child of this process as listed in /proc (which can miss a child that is created
// or reaped while the list is read, so callers where that can happen repeat until a pass finds
// nothing to do), returning false if it cannot be read (all async-signal-safe, as it is called in
// signal handlers):
static bool for_each_child(std::invocable<pid_t> auto const & f) {
    auto const fd = open(children_file, O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
        return false;
    }
    pid_t pid = 0;
    bool digits = false;
    for (;;) {
        char buf[4096];
        auto const n = read(fd, buf, sizeof (buf));
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            (void) close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        for (auto const c: std::span(buf, n)) {
            if (c >= '0' && c <= '9') {
                pid = pid * 10 + (c - '0');
                digits = true;
            } else {
                if (digits) {
                    f(pid);
                }
                pid = 0;
                digits = false;
            }
        }
    }
    if (digits) {
        f(pid);
    }
    (void) close(fd);
    return true;
}

static bool is_inherited(pid_t pid) { return std::ranges::find(inherited, pid) != inherited.end(); }

#endif

[[noreturn]] static void terminate(pid_t group, bool info, int status) {
    if (group != 0) {
        assert(group > 1);
            // non-negative as `pstree -al -...` would presumably be invalid, and not 1 as
            // `kill(-1, ...)` would have special semantics
#if defined __linux__
        // Keep reap_handler away from the tree-info process and from the processes killed below:
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGCHLD);
        (void) sigprocmask(SIG_BLOCK, &blocked, nullptr);
#endif
        if (info) {
            static std::atomic_flag already;
            if (!already.test_and_set()) {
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
#if defined __linux__
                    (void) sigprocmask(SIG_UNBLOCK, &blocked, nullptr);
#endif
                    if (setpgid(0, group) == -1) {
                        write_err("kill-wrapper tree-info setpgid failed\n");
                        std::_Exit(EXIT_FAILURE);
                    }
                    execl(command, command, argument, nullptr);
                    write_err("kill-wrapper tree-info execl failed\n");
                    std::_Exit(EXIT_FAILURE);
                }
                alarm(timeout);
                while (waitpid(ch, nullptr, 0) == -1) {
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
            bool zombie = false;
#if defined __APPLE__
            // On macOS, kill fails with EPERM when the process group holds nothing but zombies, as
            // when its leader has exited and is kept as a zombie:
            if (errno == EPERM) {
                siginfo_t stat;
                stat.si_pid = 0;
                zombie = waitid(P_PID, group, &stat, WEXITED | WNOHANG | WNOWAIT) == 0
                    && stat.si_pid == group;
            }
#endif
            if (!zombie) {
                write_err("kill-wrapper kill failed\n"); // declare defeat
            }
        }
#if defined __linux__
        // Keep further signals from ending the loop below early, or from making a nested terminate
        // skip it after `killing` is set (as the loop is bounded anyway):
        sigaddset(&blocked, SIGALRM);
        sigaddset(&blocked, SIGINT);
        sigaddset(&blocked, SIGTERM);
        (void) sigprocmask(SIG_BLOCK, &blocked, nullptr);
        // Kill all remaining descendants (which become children of this process as their parents
        // die), polling until none are left, but giving up after about ten seconds (e.g., for a
        // process in uninterruptible sleep) without changing the exit status:
        static std::atomic_flag killing;
        if (subreaper && !killing.test_and_set()) {
            alarm(0);
            int descendants;
            // Count the process group leader until it has terminated (as only then have all its
            // children become children of this process) without reaping it (so that the process
            // group ID cannot be reused), and kill every other descendant that became a child of
            // this process, reaping it once it has terminated:
            auto const kill_child = [group, &descendants](pid_t pid) {
                if (pid == group) {
                    siginfo_t stat;
                    stat.si_pid = 0;
                    if (waitid(P_PID, pid, &stat, WEXITED | WNOHANG | WNOWAIT) == 0
                        && stat.si_pid == 0)
                    {
                        ++descendants;
                    }
                } else if (!is_inherited(pid)) {
                    ++descendants;
                    (void) kill(pid, SIGKILL); // best effort
                    (void) waitpid(pid, nullptr, WNOHANG);
                }
            };
            for (int round = 0;; ++round) {
                descendants = 0;
                if (!for_each_child(kill_child)) {
                    write_err("kill-wrapper could not list the descendants\n");
                    break;
                }
                if (descendants == 0) {
                    break;
                }
                if (round == 1000) {
                    write_err("kill-wrapper could not kill all descendants\n");
                    break;
                }
                (void) poll(nullptr, 0, 10);
            }
        }
#endif
    }
    std::_Exit(status);
}

static_assert(std::atomic<pid_t>::is_always_lock_free);
static std::atomic<pid_t> group = 0;

[[noreturn]] static void terminate_handler(int signal) {
    terminate(group, signal != SIGINT, EXIT_FAILURE);
}

#if defined __linux__

// Reap the descendants that became children of this process and terminated (as otherwise their
// zombies would stay around, and e.g. a `kill -0` loop waiting for one of them would never end):
static void reap_handler(int) {
    auto const saved = errno;
    // Repeat as long as a pass reaped a child (as reaping while reading the list of children can
    // make the reading skip other children):
    bool reaped;
    do {
        reaped = false;
        (void) for_each_child([&reaped](pid_t pid) {
            // Leave the zombie of the process group leader alone (see `WNOWAIT` in `main`):
            if (pid != group && !is_inherited(pid) && waitpid(pid, nullptr, WNOHANG) > 0) {
                reaped = true;
            }
        });
    } while (reaped);
    errno = saved;
}

#endif

int main(int argc, char ** argv) {
    if (argc < 2 || argc > 3) {
        std::cerr
            << "must be called with one or two arguments, command and optional timeout (in\n"
               "seconds)\n";
        return EXIT_FAILURE;
    }
    // Let an implicit or explicit timeout value of zero denote no timeout:
    if (argc == 3) {
        auto const last = argv[2] + std::strlen(argv[2]);
        auto const [end, ec] = std::from_chars(argv[2], last, timeout);
        if (ec != std::errc() || end != last) {
            std::cerr << "timeout argument must be a non-negative number of seconds\n";
            return EXIT_FAILURE;
        }
    }
    init_command(argv[0]);
    struct sigaction sa;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sa.sa_handler = &terminate_handler;
    if (sigaction(SIGINT, &sa, nullptr) == -1) { // for killing with ctrl-C
        std::perror("kill-wrapper sigaction");
        return EXIT_FAILURE;
    }
    if (sigaction(SIGTERM, &sa, nullptr) == -1) { // for killing from Jenkins
        std::perror("kill-wrapper sigaction");
        return EXIT_FAILURE;
    }
    int stdout_fds[2];
    if (pipe(stdout_fds) == -1) {
        std::perror("kill-wrapper pipe");
        return EXIT_FAILURE;
    }
    int block_fds[2];
    if (pipe(block_fds) == -1) {
        std::perror("kill-wrapper pipe");
        return EXIT_FAILURE;
    }
#if defined __linux__
    // Make orphaned descendants children of this process instead of init, so that terminate can
    // also find and kill those that left the process group (if /proc lists children at all, and
    // before the fork, as Linux before 4.11 only looks for a subreaper among the ancestors that
    // already were subreapers when a process was forked), remembering the children it already has:
    children_file
        = (new std::string("/proc/self/task/" + std::to_string(getpid()) + "/children"))->c_str();
    if (for_each_child([](pid_t pid) { inherited.push_back(pid); })
        && prctl(PR_SET_CHILD_SUBREAPER, 1) == 0)
    {
        subreaper = true;
    } else {
        std::perror("kill-wrapper cannot become a child subreaper (only kills its process group)");
    }
#endif
    pid_t ch = fork();
    if (ch == -1) {
        std::perror("kill-wrapper fork");
        return EXIT_FAILURE;
    }
    if (ch == 0) { // child
        // If the child receives SIGINT or SIGTERM before they are set here (and thus calls
        // `terminate_handler`), that would be harmless:
        sa.sa_handler = SIG_DFL;
        if (sigaction(SIGINT, &sa, nullptr) == -1) {
            std::perror("kill-wrapper child sigaction");
            return EXIT_FAILURE;
        }
        // Ignore SIGTERM, which Jenkins sends to every process, but which we only need on the
        // parent process:
        sa.sa_handler = SIG_IGN;
        if (sigaction(SIGTERM, &sa, nullptr) == -1) {
            std::perror("kill-wrapper child sigaction");
            return EXIT_FAILURE;
        }
        if (close(stdout_fds[0]) == -1) {
            std::perror("kill-wrapper child close");
            return EXIT_FAILURE;
        }
        // For simplicity, we send both the child's stdout and stderr to the parent's stdout:
        if (dup2(stdout_fds[1], 1) == -1) {
            std::perror("kill-wrapper child dup2");
            return EXIT_FAILURE;
        }
        if (dup2(stdout_fds[1], 2) == -1) {
            std::perror("kill-wrapper child dup2");
            return EXIT_FAILURE;
        }
        if (stdout_fds[1] > 2 && close(stdout_fds[1]) == -1) {
            std::perror("kill-wrapper child close");
            return EXIT_FAILURE;
        }
        if (close(block_fds[1]) == -1) {
            std::perror("kill-wrapper child close");
            return EXIT_FAILURE;
        }
        char buf;
        auto const n = read(block_fds[0], &buf, 1);
        if (n != 1) {
            std::perror("kill-wrapper child read");
            return EXIT_FAILURE;
        }
        if (close(block_fds[0]) == -1) {
            std::perror("kill-wrapper child close");
            return EXIT_FAILURE;
        }
        // Do not directly execute in this process, to make sure it keeps ignoring SIGTERM (see
        // above):
        assert(argv[1] != nullptr); // `std::system(nullptr)` would have special semantics
        auto const stat = std::system(argv[1]);
        if (stat == -1) {
            std::perror("kill-wrapper child system");
            return EXIT_FAILURE;
        }
        return WIFEXITED(stat) ? WEXITSTATUS(stat) : EXIT_FAILURE;
    }
    if (setpgid(ch, ch) == -1) {
        std::perror("kill-wrapper setpgid");
        if (kill(ch, SIGKILL) == -1) {
            std::perror("kill-wrapper kill"); // declare defeat
        }
        return EXIT_FAILURE;
    }
    auto const [end, ec] = std::to_chars(argument, argument + std::size(argument) - 1, ch);
    assert(ec == std::errc());
    *end = '\0';
    group = ch;
#if defined __linux__
    if (subreaper) {
        sa.sa_handler = &reap_handler;
        sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
        if (sigaction(SIGCHLD, &sa, nullptr) == -1) {
            std::perror("kill-wrapper sigaction");
            if (kill(ch, SIGKILL) == -1) {
                std::perror("kill-wrapper kill"); // declare defeat
            }
            return EXIT_FAILURE;
        }
    }
#endif
    // Block the child from spawning further processes until the parent has successfully set up the
    // process group kill facility now:
    char buf = 0;
    if (write(block_fds[1], &buf, 1) != 1) {
        std::perror("kill-wrapper write");
        if (kill(ch, SIGKILL) == -1) {
            std::perror("kill-wrapper kill"); // declare defeat
        }
        return EXIT_FAILURE;
    }
    bool info = true;
    int status = EXIT_FAILURE;
    if (close(block_fds[0]) == -1) {
        std::perror("kill-wrapper close");
        goto failure;
    }
    if (close(block_fds[1]) == -1) {
        std::perror("kill-wrapper close");
        goto failure;
    }
    if (close(stdout_fds[1]) == -1) {
        std::perror("kill-wrapper close");
        goto failure;
    }
    sa.sa_handler = &terminate_handler;
    sa.sa_flags = SA_NODEFER;
    if (sigaction(SIGALRM, &sa, nullptr) == -1) {
        std::perror("kill-wrapper sigaction");
        goto failure;
    }
    for (;;) {
        alarm(timeout);
        char buf[1024];
        ssize_t n = read(stdout_fds[0], buf, sizeof (buf));
        alarm(0);
        if (n == -1) {
            if (errno != EINTR) {
                std::perror("kill-wrapper read");
                goto failure;
            }
            n = 0;
        } else if (n == 0) {
            break;
        }
        assert(n >= 0);
        char const * p = buf;
        while (n != 0) {
            ssize_t n2 = write(1, p, n);
            if (n2 == -1) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    // The O_NONBLOCK flag lives on the shared open file description and so
                    // can be set behind our back.  Wait for room rather than
                    // losing output; keep the no-output watchdog armed so a
                    // reader that never drains is still caught.
                    pollfd pfd;
                    pfd.fd = 1;
                    pfd.events = POLLOUT;
                    pfd.revents = 0;
                    alarm(timeout);
                    // Keep waiting when a SIGCHLD for reap_handler interrupts poll (which
                    // SA_RESTART does not restart):
                    while (poll(&pfd, 1, -1) == -1 && errno == EINTR) {}
                    alarm(0);
                    n2 = 0;
                } else if (errno == EINTR) {
                    n2 = 0;
                } else {
                    std::perror("kill-wrapper write");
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
            std::perror("kill-wrapper waitid");
            goto failure;
        }
    }
    if (stat.si_code == CLD_EXITED) {
        info = false;
        status = stat.si_status;
    }
    // Always send SIGKILL to the process group to ensure no spawned processes (at least those that
    // didn't change process group, or all of them on Linux) survive even upon successful execution:
failure:
    terminate(ch, info, status);
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab cinoptions=b1,g0,N-s cinkeys+=0=break: */
