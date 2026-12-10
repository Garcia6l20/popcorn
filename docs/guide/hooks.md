# Hooks, probes and calls

Hooks watch or change what the firmware does without editing it. The examples on this page use
the gpio firmware, where a press on PC13 runs `HAL_GPIO_EXTI_Falling_Callback`, which counts it
in `presses` and toggles the LED. Run the machine for a millisecond first, so the firmware has
configured the pin.

## Intercept a function

```python
--8<-- "guide/test_hooks.py:intercept"
```

`machine.intercept(fn, handler)` stops each call of `fn` at its first instruction and runs
`handler(call)`. `fn` is a symbol name, a `Symbol` or an address. A C++ name takes the forms listed in
[Symbol names](running.md#symbol-names). Without a handler the call is a
decorator. The handler returns one of:

- `call.proceed()` runs the function.
- `call.returns(value)` skips the function and returns `value`. `None` returns from a void
  function.
- `call.stop(reason)` ends the run.

`call.arg(i)` and `call.args_typed()` read the arguments, typed from DWARF. The handler runs
holding the GIL, may read the machine, and must not await. An exception it raises reaches the
run with its traceback. `once=True` removes the intercept after its first call.

A handler reads the time of its site: `machine.time` inside the handler equals the time a
`run(until=fn)` stops at, and `call.stop()` reports the same `Stop.instructions` and `Stop.time`. The
site is the instruction at the address, so an intercept at an address inside a function sees the
time of that instruction. An exception or a fault in the block counts the whole block.

An address inside a Thumb IT block stops after the block in a run, with the block counted in full,
and an instruction the IT condition skips never reaches its handler. Under `step` the handler runs
when its instruction runs and reads a count and time that include that instruction, and
`call.stop()` lands right after it. An intercept or probe on an instruction inside a block reads the
IT state of its instruction in xPSR. `call.returns()` at such an address raises `EmulationError`
once the handler has returned, its side effects stay: the engine runs an IT block to its end, so the
return cannot take effect at the site. It raises also when the translated block starts inside the IT
block, past a page boundary or in a run resumed there. A write of `m.reg.pc` that moves pc from a
handler at such an address raises `EmulationError` too, and so does one from a watch or a model
access on an instruction inside a block. A model access served without an exact pc, as on a machine
with no watch, memory trace or coverage, raises when its translated block holds an IT block or
starts inside one. A model event callback between two instructions writes pc as a stop does: it
leaves the block. The IT instruction itself and the instruction after the block are ordinary sites.

A write of `m.reg.pc` that moves pc from a return hook that an exception return completes raises
`EmulationError`, and so does one from a model access during an exception entry or return, such as
the stacking of a frame into a peripheral window: the exception entry or return sets pc. The
entry or return finishes first, then the run stops with the error. A Secure `blxns` with its stack
inside a peripheral window stores its return frame through the model, and a pc write from that
access is lost with no error: the `blxns` sets pc to its target after it.

An access to unmapped memory inside an IT block stops the run as a fault with the block counted in
full. The engine runs the block as one instruction: a faulting load stops at the load, while after
a faulting store the rest of the block runs and the stop lands on its last instruction.

Under `step` a fault inside an IT block counts the instructions up to the faulting one, not the rest
of the block. An unmapped store before the last instruction of the block and a store a peripheral
window refuses report pc at the next instruction, with the IT state advanced past the store. An
unmapped store that is the last instruction of the block reports the store itself, with its IT
state. A load from unmapped memory reports the load.

`machine.intercept_log(fn)` lists every call the intercepts of `fn` saw, with its arguments and the
value it returned.

```python
--8<-- "guide/test_hooks.py:replace"
```

Skipping `HAL_GPIO_TogglePin` leaves the LED off while the firmware still counts the press.

`machine.intercepted(fn, handler)` is a context manager for an intercept that lives for one block.
`intercept.remove()` and `machine.remove_hooks()` remove them. The pytest plugin removes the hooks of a
test before the next one starts.

### Scripted answers

```python
--8<-- "guide/test_hooks.py:script"
```

`machine.script(fn, replies)` answers the first calls of `fn` with `replies` in order, then runs
the original.

## Return hooks

```python
--8<-- "guide/test_hooks.py:return"
```

`machine.on_return(fn, handler)` calls `handler(returned)` each time `fn` returns. A `Returned`
holds the entry arguments, the return value and the instructions the call took, counted from the
function's first instruction. The function needs a DWARF signature.

`machine.record_returns(fn, convert)` records each return with its virtual time. Without
`convert`, the machine thread appends the entries natively with no GIL. With `convert`, as
below, each return takes the GIL:

```python
--8<-- "guide/test_hooks.py:record"
```

`recording.mark()` marks a point and `recording.since(mark)` returns the `Recorded` entries
after it, each with `at` and `value`.

## Watch memory

```python
--8<-- "guide/test_hooks.py:watch"
```

`machine.watch(target, size, kind)` watches `size` bytes at an address or symbol for reads,
writes or both. It sees accesses by the CPU and by DMA. Each hit is a `WatchHit` with the `pc`,
the `address`, the `value`, whether it was a `write` and the `initiator`. `watch.remove()` ends it.

With no handler every hit stops the run:

```python
--8<-- "guide/test_hooks.py:watch_stop"
```

A handler returns `WatchAction.STOP` or `WatchAction.RESUME`. `None` means resume. A handler runs
holding the GIL, so prefer a probe or a recording when you only count.

## Probe an address

```python
--8<-- "guide/test_hooks.py:probe"
```

`machine.probe(target)` counts the core's arrivals at an address natively. It takes no handler and
takes no GIL. `probe.count` and
`probe.first_at` read the result at any time. `await probe.hit(within=)` waits for the first
arrival. A probe never stops the run.

With `state="secure"` or `"nonsecure"` it counts the arrivals in that TrustZone state only.

## Wait for a condition

```python
--8<-- "guide/test_hooks.py:condition"
```

A `Condition` compares one plain-memory value with a constant: `machine.ref.var("presses").eq(1)`
and its siblings `ne`, `lt`, `le`, `gt` and `ge`. `machine.wait_for(condition, for_=)` runs until
it holds, with a USER stop, or until `for_` elapses, with a TIME stop. `popcorn.any_of(...)` and
`popcorn.all_of(...)` combine conditions, and `stop.fired` lists the members that held.

In a free run, `async with machine.running()`, a condition is evaluated natively with no Python.

For anything a condition cannot say, pass a predicate:

```python
--8<-- "guide/test_hooks.py:predicate"
```

`wait_until(predicate, for_=)` returns the virtual time at which `predicate(machine)` first held,
or `None`. The predicate is sync and runs after each dispatched event and at instruction-count slice
ends, never per instruction and never at a wall-budget slice end. A member of a linked system
asks it after each dispatched event and once each time its core falls asleep, at that instant.
A predicate over state no event marks is asked up to `slice_instructions` (1e6 by default)
instructions late.

## Call a firmware function

```python
--8<-- "guide/test_hooks.py:call"
```

`await machine.call(fn, *args)` runs a firmware function on the machine and returns a
`CallResult`. `result.value` is the return value and `result.stop` how the call ended. The
argument count and types come from DWARF when the image has them. When the call returns, the
registers and the execution context come back as they were. Writes to memory and to the
peripherals stay.

The call runs with interrupts masked unless you pass `interrupts=True`. `reset=True` or
`reset=snapshot` restores a state first. `budget=` bounds the call. An exception
a handler or a model raises during the call ends it and restores the context the same way.

A function that uses the FPU needs CP10 and CP11 granted in CPACR, as on silicon. CPACR is 0
after a reset, so call such a function after the firmware's `SystemInit`, or write
`machine.mem.u32[0xE000_ED88] = 0x00F0_0000` first. Otherwise its first FP instruction takes a
UsageFault NOCP. On a TrustZone core that write grants the Secure state. A call into Non-secure FP
code also needs CP10 and CP11 in NSACR, `machine.mem.u32[0xE000_ED8C] = 0x0C00`, and in CPACR_NS,
`machine.mem.u32[0xE002_ED88] = 0x00F0_0000`.

## Which one to use

| Need | Use |
|---|---|
| Know the arguments of a call | `intercept` and `intercept_log` |
| Change a result or skip a function | `intercept` with `returns` |
| Count calls or find when one happened | `probe` |
| Record results with times | `record_returns` |
| Catch a write by the CPU or by DMA | `watch` |
| Wait for a variable | `wait_for` with a `Condition` |
| Run firmware code from the test | `call` |
