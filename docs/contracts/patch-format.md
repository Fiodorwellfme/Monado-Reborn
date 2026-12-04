# Contract: patch format

`games/<id>/patches.py` defines `PATCHES = { address: Patch }`, each `Patch` with:
- `expected`: the expected original bytes (u32). If they don't match, the generator aborts with the address and the
  bytes found.
- `emit(gen, addr) -> str`: the replacement C.
- `req`: the requirement or task that justifies it (mandatory).
- `note`: why.

A `LocalOpPatch` replaces a plain instruction with C that falls through
and has no hidden general-register access. It uses direct `c->x[n]` or
`c->sp` references so the lifter can rewrite them into locals.

A `CallPatch` replaces a direct call and must fall through on return.
Its guest register accesses go through `Cpu`. The lifter spills dirty
general-register locals before the replacement and reloads them after
it. Other patches retain the default register handling.

A `SyncedOpPatch` runs the original instruction, spills local registers,
and invokes a helper with the current `Cpu`. The lifter reloads the locals
after the helper. A patch with a branch target jumps there only when the
helper returns true. The target must be an aligned instruction within
the same function. Conditional patches preserve the original instruction
on builds where the helper is unavailable.
