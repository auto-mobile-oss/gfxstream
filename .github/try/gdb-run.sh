#!/bin/bash
# --run_under wrapper: runs the test under gdb. On a crash, on the test's SIGUSR2 (a teardown that
# timed out) and at 90 s, every thread's stack.
args=(-q -batch -nx -return-child-result
  -ex 'set pagination off' -ex 'set print thread-events off'
  -ex 'handle SIGPIPE SIG32 SIG33 SIG34 SIG35 SIG36 nostop noprint pass'
  -ex 'handle SIGUSR2 stop print nopass'
  -ex 'run')
for _ in 1 2 3; do
  args+=(-ex 'echo === GDB STOP\n' -ex 'info program' -ex 'thread apply all bt 40' -ex 'continue')
done
args+=(-ex 'kill')
exec timeout -s KILL 150 gdb "${args[@]}" --args "$@"
