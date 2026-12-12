# Faults and errors

A processor fault either stops the run or enters the firmware's handler. `faults=` on the
machine description chooses:

```python
--8<-- "guide/test_faults.py:descriptions"
```

## A fault stops the run

Under the default `faults="stop"`, a fault ends the run with a FAULT stop at the faulting
instruction. Here the test makes the core jump to address 0, as a call through a null function
pointer does:

```python
--8<-- "guide/test_faults.py:stop"
```

`stop.fault` is a `popcorn.Fault`:

- `kind`, a `popcorn.FaultKind`, such as BUS or USAGE.
- `address`, the data address an access faulted at, or the instruction address of a fetch.
- `cfsr` and `hfsr`, the raw fault status registers. Here CFSR has IBUSERR set, bit 8.

Nothing is mapped at address 0 on the STM32U5, as on silicon. A load or store through a null
pointer stops the same way, with PRECISERR and BFARVALID set and BFAR 0.

Fault classes and addresses:

- An alignment abort, such as an unaligned LDREX, is a UsageFault with UNALIGNED set in CFSR,
  not a BusFault.
- A data abort reports the data address the access faulted at, not the PC.
- An access the bus firewall refuses with a bus error is a precise BusFault with BFAR set to the
  address. A Non-secure load from a Secure peripheral, such as GTZC TZSC, is one.
- A bus error a peripheral model raises is an imprecise BusFault with no BFAR. A Python model
  raises one by returning `None` from an `on_read` handler.
- An imprecise BusFault that cannot preempt, such as one raised under FAULTMASK, pends as on
  silicon. The run stops when the BusFault, or the HardFault it escalates to, is entered, with
  the fault's kind and address and the CFSR and HFSR at entry. Clearing SHCSR.BUSFAULTPENDED
  first drops it, and the run goes on. A second such fault that pends another exception, such as
  the HardFault of a BusFault disabled in between, stops the run at once.
- With CCR.BFHFNMIGN set, a precise BusFault of a load or store made under FAULTMASK, or in the
  HardFault or NMI handler, sets PRECISERR, BFARVALID and BFAR, and the run goes on at the next
  instruction under both policies. The instruction's base register write-back applies, as on
  silicon. A load leaves the registers from the faulting access on unchanged, which the
  architecture leaves UNKNOWN, and a store writes nothing from the faulting access on. A load or
  store multiple ends at the faulting access, where silicon makes the remaining ones.

A failing test's report decodes the fault registers and shows the call stack.
A test that raised a `ModelError`, such as from a strict model, shows the error once, and each
machine with no stop shows its registers and the call stack from them. A model error is raised
at the end of the block holding the access, so the first frame of the machine that raised it can
be later than the accessing instruction, often in its caller.

## The firmware takes the fault

Under `faults="handler"`, the core enters the firmware's HardFault, MemManage, BusFault,
UsageFault or SecureFault handler, as silicon does, and the run goes on:

```python
--8<-- "guide/test_faults.py:handler"
```

The BusFault here escalates to HardFault, because the firmware did not enable BusFault in
SHCSR: IPSR reads 3 and HFSR has FORCED set. Some faults stop the run under both policies, such as a lockup.
[Limits](../support/generated/limits/core.md#core-faults) lists them.

A handler that sets FAULTMASK and returns from HardFault keeps it set on an ARMv8-M core, and
loses it on an ARMv7-M core. Any other return, NMI's aside, clears it on both.
[Limits](../support/generated/limits/core.md#faultmask-on-exception-return) has the rule.

A FAULTMASK write in a HardFault or NMI handler, `CPSID f` or `MSR FAULTMASK`, takes effect in the
model. Silicon ignores it: measured with `CPSID f` in a HardFault handler on an STM32U575ZITxQ, while
`MSR FAULTMASK`, NMI and ARMv7-M follow DDI0553B and DDI0403E. A handler of a configurable fault
takes the write in the model and on silicon, measured with `CPSID f` on an STM32U575ZITxQ.
[Limits](../support/generated/limits/core.md#faultmask-write-at-negative-priority)
has the rule.

## Host accesses

A host read or write through `m.mem` that the bus refuses raises `popcorn.BusAccessError`, a
`popcorn.EmulationError`. It does not fault the core. `denied` is False when nothing is mapped at
the address, as at address 0, and True when a security attribute refuses the access.

```python
--8<-- "guide/test_faults.py:host"
```

## Unmodelled data

A host access over the bus to data no model serves raises `ModelError` and logs nothing,
whatever `strict` says, with or without TrustZone. The register storage stays reachable:

```python
--8<-- "guide/test_faults.py:unmodelled"
```

The TSC of the STM32U575 has no model, and neither has the CTI at 0xE0042000. `read()` raises,
`poke()` stores without any model involved, and the `value` getter reads the storage.

Host accesses over the bus are `m.mem` with its `secure` and `nonsecure` views, `m.ref.mem`,
and a register's `read()`, `write()` and `value` setter. Unmodelled data is:

- every register of a peripheral without a model
- an offset no register covers inside a modelled peripheral
- a register a model keeps as storage only, such as every SYSCFG register but `SECCFGR`
- the debug blocks without a model: the TPIU registers the core does not serve, ETM 0xE0041000,
  CTI 0xE0042000 on the STM32U5 and STM32H5, the MCU ROM table 0xE00FE000 and the processor ROM
  table 0xE00FF000

The core serves ITM, DWT, FPB, SCS and the TPIU registers `CSPSR`, `ACPR`, `SPPR`, `FFSR`, `FFCR`,
`LAR`, `LSR`, `PIDR0`, `PIDR1`, `PIDR4` to `PIDR7` and `CIDR0` to `CIDR3`, and on a Cortex-M33
`SSPSR`, `PSCR`, `DEVID`, `DEVTYPE`, `PIDR2` and `PIDR3` too, on a Cortex-M4 `DEVID` and `DEVTYPE`
too. `DEVID` 0xCA1 and `DEVTYPE` 0x11 are measured on an STM32U575 and an STM32L476. `PSCR` keeps 5
bits, measured on the STM32U575, where RM0456 75.10.1 and RM0481 66.10.1 give 13 bits, and resets to
0xA where the manuals say 0, inferred: the board record reads 0xA at the start of a session. A host
access to one of them succeeds, for a 32-bit aligned access. They are not unmodelled data and a
privileged aligned word access never raises under `strict`. `LAR` and `LSR` read 0 to every served
access and a write to `LAR` changes nothing. Measured: a privileged Cortex-M4 read of `LSR` gives 0
after a write of 0 and of the key to `LAR`, on an STM32L476. Inferred: the `LAR` read, any other
`LAR` value, the Cortex-M33 and M3 and every host read. The registers store the written values and
no SWO output exists.

With `DEMCR.TRCENA` clear every TPIU register of a Cortex-M33 reads 1 and drops writes, measured on
an STM32U575 NUCLEO-U575ZI-Q at `SPPR`, `ACPR`, `PSCR`, `FFCR`, `CSPSR` and `DEVID`, where RM0456
75.10 names no gate. The other registers and the STM32H5 are inferred. On the STM32L1 and STM32L4
the registers read 0 and drop writes, RM0038 30.17.9 and RM0351 48.17.9. `ITM`, `DWT`, `FPB` and
`SCS` are not gated.

The debug domain keeps its state over every reset but a power-on or brown-out reset, so a system,
software, pin, watchdog, window watchdog, low-power exit and option-load reset keep it. It holds the
TPIU registers, `ITM_TER`, `ITM_TPR`, `ITM_TCR` and the `DEMCR` bits a Cold reset alone clears,
DDI0553B B1.1, D1.2.37 and D1.2.160 to D1.2.162, DDI0403E C1.6.5 and C1.7. The retention is measured
for `ACPR`, `SPPR`, `FFCR`, `PSCR`, `ITM_TER`, `ITM_TPR`, `ITM_TCR` and the STM32U575 `DEMCR` bits,
and inferred for the rest. Those `DEMCR` bits are `TRCENA`, `VC_HARDERR`, `VC_INTERR`, `VC_BUSERR`,
`VC_STATERR`, `VC_CHKERR`, `VC_NOCPERR`, `VC_MMERR` and `VC_CORERESET`, and `VC_SFERR` on a
Cortex-M33. The DebugMonitor bits `UMON_EN`, `MON_REQ`, `MON_STEP`, `MON_PEND` and `MON_EN` and
`SDME` reset on every kind. On a Cortex-M33 `DWT_CTRL`, `DWT_COMPn` and `DWT_FUNCTIONn` stay too and
a stopped `CYCCNT` keeps its value, measured on the STM32U575 after SYSRESETREQ and NRST for n = 0
and 1, inferred for the other comparators, where DDI0553B D1.2.58 and D1.2.64 name only `CYCCNTENA`
and `MATCH`. A `CYCCNT` that counts continues from its value, inferred. On a Cortex-M4
`DWT_CTRL.CYCCNTENA` stays and `CYCCNT` counts again from 0, measured on the STM32L476, and the
other `DWT` words reset, where DDI0403E C1.8.6 and DDI0439B Table 9-1 give the DWT no power-on-only
rule. A Cortex-M3 clears every `DWT` register on every kind, inferred. The FPB holds no state. A
snapshot restore keeps the retained words. Which STM32 reset sources reach the debug domain is
inferred, no local manual names them, and so is the low-power exit, where the core power domain is
off. The L4 and L1 retention rests on DDI0403E, the Cortex-M4 TRM, DDI0439B Table 8-4, marks only
`DFSR` as reset by a power-on reset alone.

On a Cortex-M4 and M3 `ITM_LSR` reads 1, and 3 while the software lock is set. A privileged write
of 0xC5ACCE55 to `ITM_LAR` clears the lock and any other value sets it, a narrow write too,
inferred, and an unprivileged write is ignored. A set lock drops a write to `ITM_TCR`, measured
on an STM32L476, and to `ITM_TER` and `ITM_TPR`, inferred. The lock survives a reset the debug
domain keeps. A host access stands for a debugger and does not see the lock: it reads `ITM_LSR`
as 0 and its `ITM_LAR` write changes nothing, DDI0553B D1.2.149 and D1.2.150, inferred for the
Cortex-M4 and M3 since DDI0403E does not repeat them, and its writes to `ITM_TCR`, `ITM_TER` and
`ITM_TPR` land while the lock is set, inferred. A DMA master has no route to the private
peripheral bus on silicon and the model serves its ITM access as a CPU access, which obeys and
reads the lock, both inferred. A Cortex-M33 reads `ITM_LSR` as 0, measured on an STM32U575, and
ignores `ITM_LAR`, inferred.

The `value` getter, the field getters and `poke()` go to the register storage, without the
model. Firmware and DMA accesses follow other rules:

- A firmware access to a register without a model logs a model warning once per register. Under
  `strict` it raises `ModelError`.
- A firmware or DMA access to an offset no register covers reads 0, drops writes and logs a model
  warning once per offset. Under `strict` it raises `ModelError`.
- A firmware write to a SYSCFG storage register lands and logs one model warning per register.
  Under `strict` it raises `ModelError` before the store.
- An unprivileged firmware access to any block of the private peripheral bus, 0xE0000000 to
  0xE00FFFFF, takes a precise BusFault with `CFSR` 0x8200 and `BFAR` set to the address, and
  changes nothing. It raises `HardFault` when `SHCSR.BUSFAULTENA` is clear and is skipped under
  `CCR.BFHFNMIGN` at a negative execution priority. The rule covers ITM, DWT, FPB, SCS, the TPIU,
  the ETM, the CTI, the ROM tables and the DBGMCU where it sits in the bus, at any size and at any
  offset, served or not, and it raises no `model_warning` and no `ModelError` under `strict`. The
  exceptions are `STIR` when `CCR.USERSETMPEND` is set, and the ITM registers the core implements,
  the stimulus ports `ITM_STIM0` to `ITM_STIM31`, `ITM_TER`, `ITM_TPR`, `ITM_TCR` and the ID
  registers, whose unprivileged use `ITM_TPR` shapes. `ITM_LAR` and `ITM_LSR` take unprivileged
  access on a Cortex-M4 and M3 too, inferred, no ARMv7-M manual lists them. On a Cortex-M33 an
  unprivileged read of any ITM register completes, the TRM says "In user mode, all registers can
  be read", `INT_ATVALID` inferred, and an unprivileged write to `INT_ATREADY`, `INT_ATVALID` or
  `ITM_ITCTRL` is ignored, the TRM says "Invalid user mode writes to the ITM registers are
  discarded". An unprivileged read of any other ITM offset reads 0 and a write to one is ignored,
  with no BusFault, measured at three offsets on the STM32U575 and at seven on the STM32L476,
  inferred for the other cores. The DBGMCU is at 0xE0044000 on the STM32U5 and 0xE0042000 on the
  STM32L1 and STM32L4. An unprivileged read of it faults, measured at three offsets on the
  STM32U575 and two on the STM32L476, 50 of 50 each, the reference manuals name no rule, and the
  STM32L1 takes the rule, inferred. The STM32H5 DBGMCU is at 0x44024000 for the CPU, outside the
  bus, and takes unprivileged access, inferred. A DMA, debugger or host access is not subject to
  the rule.
- A privileged firmware access to a TPIU register the core serves reads and writes it, with no
  warning. A DMA access to it, a byte or halfword access and every other TPIU offset, `PSCR`,
  `CLAIMSET` and `CLAIMCLR` included, follow the next rule.
- A privileged firmware or any DMA access to a debug block without a model reads 0 and drops
  writes, with one model warning per block. Under `strict` it raises `ModelError` naming the
  block. The ROM tables read 0, not their entries, so a ROM table walk ends at its first entry.

## Clock gating

An STM32 peripheral whose RCC bus clock enable bit is 0 does not answer the bus. Firmware that
forgets `__HAL_RCC_CRC_CLK_ENABLE()` fails as it would on a board. In popcorn it reads zeros and
loses its writes:

```python
--8<-- "guide/test_faults.py:gated"
```

- Gated initiators are the core and the DMA controllers. Host accesses through `m.mem`, register
  `read()`, `write()` and `value`, and `poke()` are served, so a test sets registers up without
  enabling the clock.
- A read of a gated peripheral gives 0 and a write is lost. No model handler runs.
- Each gated peripheral logs one model warning per machine, at its first gated access. Enabling
  the clock does not rearm it.
- Under `strict` or `strict_peripherals` the access raises `ModelError`:

```python
--8<-- "guide/test_faults.py:gated_strict"
```

- `machine.periph.<NAME>.clock_gated` tells whether the clock is gated. Writing the enable bit
  updates it at once.
- The enable gates register access only. Timers keep counting, transfers keep running and
  events stay queued while the clock is off.
- Read 0 and write lost are inferred, the reference manuals say only that access is not
  supported. The [RCC limits](../support/generated/limits/rcc.md#clock-gates) list the instances
  gated on a host block's bit.

## Errors

popcorn raises these exceptions, all exported from `popcorn`:

| Exception | Raised when |
|---|---|
| `ConfigError` | A description, option or argument is invalid. |
| `MissingInput` | An image, a description source or an ST install is missing. |
| `ImageError` | An image cannot be read or does not fit the memory map. |
| `SymbolError` | A symbol or variable name is not in the loaded images, or several symbols match it. |
| `EmulationError` | A run, call or host access cannot complete. |
| `FaultError` | A processor fault stopped a step that expected to finish, such as `boot_machine`. |
| `BudgetExceeded` | An instruction budget ran out where a stop was expected, such as in `boot_machine`. `budget` is the budget given, `instructions` the count the run reached. |
| `ModelError` | A model failed, or an unmodelled access ran under `strict`. |
| `UnmodelledConfig` | The firmware configured a feature a model does not cover. |
| `BusAccessError` | The bus refused a host access through `m.mem`. |
| `MachineBusy` | A run, step, call or wait started while another is active. |
