#include "nix/util/processes.hh"
#include "nix/util/current-process.hh"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#ifdef __linux__
#  include <atomic>
#  include <fcntl.h>
#  include <sched.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace nix {

/* ----------------------------------------------------------------------------
 * statusOk
 * --------------------------------------------------------------------------*/

TEST(statusOk, zeroIsOk)
{
    ASSERT_EQ(statusOk(0), true);
    ASSERT_EQ(statusOk(1), false);
}

/* ----------------------------------------------------------------------------
 * runProgram
 * --------------------------------------------------------------------------*/

TEST(runProgram, worksTrivial)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);

    for (bool isInteractive : {false, true}) {
        std::string output;
        ASSERT_NO_THROW({
            output = runProgram(
                *self,
                /*lookupPath=*/false,
                {
                    OS_STR("__util_test_spawn_trivial"),
                },
                /*isInteractive=*/isInteractive);
        });
        ASSERT_EQ(output, "hello");
    }
}

#ifdef _WIN32
#  define NIX_EXECUTABLE_EXTENSION ".exe"
/* FIXME: runProgram reports spawn errors as WinError, while other
   platforms conflate everything into ExecError. */
#  define NIX_SPAWN_EXCEPTION windows::WinError
#else
#  define NIX_EXECUTABLE_EXTENSION ""
#  define NIX_SPAWN_EXCEPTION ExecError
#endif

TEST(runProgram, nonexistent)
{
    /* For now spawn failures get reported as ExecError. TODO: Report the proper error that's less
       confusing. */
    ASSERT_THROW(
        runProgram("/this/path/really/should/not/exist/for/real" NIX_EXECUTABLE_EXTENSION), NIX_SPAWN_EXCEPTION);
}

TEST(runProgram2, nonexistent)
{
    ASSERT_THROW(
        {
            runProgram2({
                .program = "/this/path/really/should/not/exist/for/real" NIX_EXECUTABLE_EXTENSION,
            });
        },
        NIX_SPAWN_EXCEPTION);
}

#ifndef _WIN32 /* Leaking file descriptors into the child isn't a concern on windows. */

TEST(runProgram2, leakedFDsAreClosed)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);
    int fds[2];
    ASSERT_NE(::pipe(fds), -1);

    AutoCloseFD readSide = fds[0];
    AutoCloseFD writeSide = fds[1];

    /* Test that both fds are closed in the child. Just the one isn't always
       enough if the read side is assigned to 3 (also the fd of the relocated pipe in
       the child on linux that gets dup3-ed into). */
    ASSERT_NO_THROW(runProgram2({
        .program = *self,
        .args = {"__util_test_spawn_leaked_fds"},
        .environment = OsStringMap{{
            "NIX_CHILD_FDS_SHOULD_BE_CLOSED",
            fmt("%d,%d", readSide.get(), writeSide.get()),
        }},
    }));
}

#endif

#ifdef __linux__

/* ----------------------------------------------------------------------------
 * startProcessSharedVM
 * --------------------------------------------------------------------------*/

/* The point of this call is that the child shares the caller's address space and the
   caller stays suspended until the child execs or exits. Both halves are observable, and
   both are load-bearing: the shared address space is how the child hands results back,
   and the suspension is what makes freeing the clone stack sound. */
TEST(startProcessSharedVM, callerIsSuspendedAndAddressSpaceIsShared)
{
    std::atomic<int> handoff{0};

    Pid pid(startProcessSharedVM(
        [&]() -> int {
            handoff.store(0x5eed, std::memory_order_relaxed);
            return 0;
        },
        CLONE_VM | CLONE_VFORK));

    /* No wait() yet. Under CLONE_VFORK the child has already run to completion by the
       time clone() returns, and under CLONE_VM its store landed in *our* memory. */
    EXPECT_EQ(handoff.load(std::memory_order_relaxed), 0x5eed);

    EXPECT_TRUE(statusOk(pid.wait()));
}

TEST(startProcessSharedVM, returnValueBecomesExitStatus)
{
    Pid pid(startProcessSharedVM([]() -> int { return 42; }, CLONE_VM | CLONE_VFORK));

    int status = pid.wait();
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 42);
}

/* The child of a CLONE_VM clone exists to exec, so exercise that rather than only the
   return path --- exec is where a shared address space stops being shared. */
TEST(startProcessSharedVM, execWorks)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);
    auto path = self->string();

    Pid pid(startProcessSharedVM(
        [&]() -> int {
            /* Keep the child's "hello" out of the test log. Raw syscalls only: we are in
               the parent's address space with its other threads running. */
            int devNull = open("/dev/null", O_WRONLY);
            if (devNull >= 0)
                dup2(devNull, STDOUT_FILENO);
            execl(path.c_str(), path.c_str(), "__util_test_spawn_trivial", nullptr);
            return 127;
        },
        CLONE_VM | CLONE_VFORK));

    EXPECT_TRUE(statusOk(pid.wait()));
}

#endif

/* TODO: Test a bunch more things. */

#undef NIX_EXECUTABLE_EXTENSION
#undef NIX_SPAWN_EXCEPTION

} // namespace nix
