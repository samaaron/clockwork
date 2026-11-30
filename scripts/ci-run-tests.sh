#!/usr/bin/env bash
# Run one test binary with its arguments, print each case's name and time as
# it finishes, and if the binary prints nothing for a while, print what every
# thread in it is doing, then stop it and fail.
#
# A hung test otherwise reaches the log as a step or job timeout and nothing
# else; on a hosted macOS runner the job's log can be lost with it. Here the
# last name printed is the last case that finished, and the stacks show where
# the next one is waiting.
#
#   scripts/ci-run-tests.sh <binary> [arguments for the binary...]
#   CI_TEST_QUIET_SECONDS  how long without output counts as a hang (default 600)
#
# The binary is a Catch2 suite: --durations yes is added, so every finished
# case prints a line. The stacks come from gdb on Linux (installed only once a binary has
# hung), lldb on macOS, and cdb on Windows when the runner has it.
# Clockwork's and SuperSonic's CI run their single-process suites through this.
set -uo pipefail

if [ $# -lt 1 ]; then
    echo "usage: $0 <binary> [arguments...]" >&2
    exit 2
fi
bin=$1
shift
QUIET=${CI_TEST_QUIET_SECONDS:-600}
# Runners have sudo without a password; elsewhere the debuggers run as this user.
SUDO=$(sudo -n true 2>/dev/null && echo sudo)

out=$(mktemp)
trap 'rm -f "$out"' EXIT

dump_stacks() {
    local pid=$1
    case "$(uname -s)" in
    Linux)
        $SUDO apt-get install -y -qq gdb >/dev/null 2>&1 || { echo "gdb could not be installed: no stacks"; return; }
        # Attaching to a process this shell did not start needs this on the runner image.
        $SUDO sysctl -q -w kernel.yama.ptrace_scope=0 2>/dev/null || true
        $SUDO gdb -p "$pid" -batch -ex 'set pagination off' -ex 'thread apply all bt' 2>&1 ||
            echo "gdb could not attach to ${pid}"
        ;;
    Darwin)
        $SUDO lldb -p "$pid" --batch -o 'thread backtrace all' -o 'process detach' 2>&1 ||
            echo "lldb could not attach to ${pid}"
        ;;
    MINGW* | MSYS* | CYGWIN*)
        # cdb wants the Windows process id, not Git Bash's.
        local winpid cdb
        winpid=$(cat "/proc/${pid}/winpid" 2>/dev/null)
        cdb=$(ls "/c/Program Files (x86)/Windows Kits/10/Debuggers/"*/cdb.exe 2>/dev/null | grep -i -E 'x64|arm64' | head -1)
        if [ -n "$winpid" ] && [ -n "$cdb" ]; then
            "$cdb" -p "$winpid" -pv -c '~*k; q' 2>&1 || echo "cdb could not attach to ${winpid}"
        else
            echo "no stacks: cdb is not on this runner (or the Windows process id is unknown)"
        fi
        ;;
    *)
        echo "no stacks on $(uname -s)"
        ;;
    esac
}

# Prints what the binary wrote since the last call. $printed is how much of
# $out has been printed so far.
printed=0
flush() {
    local size
    size=$(wc -c <"$out" | tr -d ' ')
    if [ "$size" -gt "$printed" ]; then
        tail -c +"$((printed + 1))" "$out" | head -c "$((size - printed))"
        printed=$size
        return 0
    fi
    return 1
}

args=("$@")
# The binaries are Catch2 suites: --durations makes each finished case print its name.
if [[ " ${args[*]-} " != *" --durations "* ]]; then
    args+=(--durations yes)
fi

echo "=== ${bin} ${args[*]-}"
# On Linux in a process group of its own, so a hung binary's children (peer
# processes some cases start) are killed with it. setsid execs the binary
# here, so $! is the binary's own pid. (${args[@]+...}: bash 3.2, macOS's, calls an empty array unset under set -u.)
if [ "$(uname -s)" = Linux ] && command -v setsid >/dev/null 2>&1; then
    setsid "$bin" ${args[@]+"${args[@]}"} >"$out" 2>&1 &
    group=1
else
    "$bin" ${args[@]+"${args[@]}"} >"$out" 2>&1 &
    group=0
fi
pid=$!

last_output=$SECONDS
while kill -0 "$pid" 2>/dev/null; do
    sleep 5
    if flush; then
        last_output=$SECONDS
    elif [ $((SECONDS - last_output)) -ge "$QUIET" ]; then
        echo
        echo "::error::${bin} printed nothing for ${QUIET} s; the last case named above finished, the next one hung. Every thread's stack:"
        dump_stacks "$pid"
        if [ "$group" = 1 ]; then kill -9 -- "-$pid" 2>/dev/null || true; fi
        kill -9 "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
        exit 1
    fi
done

# Plain assignment, not `if ! wait`: the negation would make $? zero and a
# failing suite would leave here green.
wait "$pid"
status=$?
flush || true
if [ "$status" -ne 0 ]; then
    echo "::error::${bin} failed (exit ${status})"
fi
exit "$status"
