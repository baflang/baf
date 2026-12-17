# Roadmap

- [ ] Replace the fixed 128 KiB task stacks (`kTaskStackBytes` in `runtime/src/tasks.cpp`) with growable stacks, so deep recursion no longer hits the 4 KiB guard page and kills the process with `SIGSEGV`.
