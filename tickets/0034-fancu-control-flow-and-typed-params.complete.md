# Support ganai/cabna and ptr/str parameters inside fancu bodies

Replacement work requested after ticket 0033. Related:
[fancu-ganai-conditional.md](fancu-ganai-conditional.md).

## Implementation

- Collect matched control-flow blocks at definition time and reject mismatched
  or unclosed terminators. Evaluate conditions against the current function
  frame; nest conditionals and loops, skip inactive branches, re-evaluate
  while conditions, and propagate early `xruti` out of every enclosing block.
- Share the execution path with methods and the existing foreach path.
  While loops have a 100,000-iteration budget per invocation in bounded
  mode; `--no-loop-limit` disables that budget.
- Accept `ptr` and `str` parameters in typed short and verbal declarations.
  Preserve pointer/string payloads instead of applying numeric casts.
  FFI i32 memory helpers accept native pointers and u64 handles without
  losing native pointer bits for pointer-derived handles.
- Raw numeric u64 addresses must be exactly representable by the legacy
  evaluator; memory validity is still the caller's responsibility.

## Verification

See `tests/test-fancu-control.py`, registered as `fancu_control_flow` in CTest.
Cases exercise the two reported reproducers (7 and 10); mixed nested
control flow, zero iterations, early return, independent function frames,
methods, foreach, a 100,001-iteration loop with/without the override,
typed pointer/u64/string values, signed and unsigned i32 buffer words,
typed return values, and rejected mismatched blocks/argument types.

Scope is the legacy interpreter invoked through `jbo --run`; this ticket
does not switch `--run` to the separate runtime bytecode VM or claim
cross-platform FFI code generation is complete.

Verified on Dec 29, 2026, at public base `202f9e0`: Linux x86-64 Release
build with libffi 3.4.8 passed all 12 configured CTests. Existing English
blockless print example remains compatible; controlled function prints
execute only on the taken path. Windows, macOS and cross-target builds
were not exercised.
