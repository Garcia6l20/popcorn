# Peripheral instances

## Peripherals without a model

The [part pages](../generated/parts.md) list the instances with no model.

- A firmware access to a register of such a peripheral logs one `model_warning` per register.
  Under `strict` it raises `ModelError`.
- A host access over the bus, through `m.mem` or a register's `read()` and `write()`, raises
  `ModelError` and logs nothing, with or without `strict`.
- The `value` getter, the field getters and `poke()` reach the register storage without a model.
- An offset no register covers inside a modelled peripheral counts as unmodelled data too.
- A firmware or DMA access to an offset no register covers, in a peripheral with or without a
  model and held in RCC reset or not, reads 0, drops a write and logs one `model_warning` per
  offset. Under `strict` it raises `ModelError`. A native model's or plugin's debugger access
  through the services there under `strict` reads 0, drops a write and logs nothing.
- The debug blocks ETM, CTI and the ROM tables have no model, and neither has any TPIU offset the
  core does not serve. A privileged firmware access or a DMA access reads 0 and drops writes, with
  one `model_warning` per block. An unprivileged firmware access to them takes a BusFault, see the
  faults guide. The ROM tables read 0, so a ROM table walk ends at its first entry.
- The core serves the TPIU registers `CSPSR`, `ACPR`, `SPPR`, `FFSR`, `FFCR`, `LAR`, `LSR`, `PIDR0`,
  `PIDR1`, `PIDR4` to `PIDR7`, `CIDR0` to `CIDR3`, on a Cortex-M4 `DEVID` and `DEVTYPE` and, on a
  Cortex-M33, `SSPSR`, `PSCR`, `DEVID`, `DEVTYPE`, `PIDR2` and `PIDR3` too, for a privileged 32-bit
  aligned firmware access and for a host access. The registers store the written values and nothing
  is sent on SWO. `LAR` and `LSR` read 0 and a write to `LAR` changes nothing. Measured: a
  privileged Cortex-M4 read of `LSR` gives 0 after a write of 0 and after a write of the key to
  `LAR`, and `ACPR`, `SPPR` and `FFCR` take every write in either state, on an STM32L476
  NUCLEO-L476RG. Inferred: the `LAR` read, any other `LAR` value, the Cortex-M33 and M3 and every
  host read. `DEVID` 0xCA1 and `DEVTYPE` 0x11 are measured on an STM32U575 NUCLEO-U575ZI-Q and an
  STM32L476 NUCLEO-L476RG, bit 0 of the Cortex-M4 `DEVID` included. `PSCR` keeps 5 bits, measured on
  the STM32U575, where RM0456 75.10.1 and RM0481 66.10.1 give 13 bits. It resets to 0xA where the
  manuals say 0, inferred: the board record reads 0xA at the start of a session, a reset state and a
  state left by earlier use are not told apart. It is served on the STM32H5 through the same core,
  inferred. `CSPSR` stores any word, as the Cortex-M33 TRM and DDI0553B D1.2.251 say, inferred, the
  STM32U5 and STM32H5 reference manuals mark it read-only. The claim tag registers are not modelled.
- With `DEMCR.TRCENA` clear every served TPIU register of a Cortex-M33 reads 1, ID registers
  included, and drops writes, measured on an STM32U575 NUCLEO-U575ZI-Q at `SPPR`, `ACPR`, `PSCR`,
  `FFCR`, `CSPSR` and `DEVID`, where RM0456 75.10 names no gate. `SSPSR`, `FFSR`, `LAR`, `LSR`
  and the `PIDR` and `CIDR` words are inferred. The STM32H5 takes the rule through the same core,
  inferred. On the STM32L1 and STM32L4 they read 0 and drop writes, RM0038 30.17.9 and RM0351
  48.17.9. `ITM`, `DWT`, `FPB` and `SCS` are not gated, measured at `ITM_TER` and `DWT_COMP0` on
  the STM32U575.
- The TPIU registers, `ITM_TER`, `ITM_TPR`, `ITM_TCR`, and the `DEMCR` bits a Cold reset alone
  clears, `TRCENA` and the `VC_*` bits, survive the software and pin resets. Measured with
  SYSRESETREQ and NRST: `ACPR`, `SPPR` and `FFCR` on an STM32U575 and an STM32L476, `PSCR` and the
  `DEMCR` bits on the STM32U575, `ITM_TER`, `ITM_TPR` and `ITM_TCR` on both. The other TPIU words
  and the STM32L476 `DEMCR` bits are inferred: the probe rewrites `DEMCR` there. They survive every
  other reset kind but power-on and brown-out too, the watchdog, window watchdog, low-power exit and
  option-load resets included, inferred from the Cold and Warm reset rule of DDI0553B B1.1 and
  DDI0403E C1.6.5. On a Cortex-M33 `DWT_CTRL`, `DWT_COMP0`, `DWT_COMP1`, `DWT_FUNCTION0` and
  `DWT_FUNCTION1` with their ACTION bits survive, and a stopped `CYCCNT` keeps its value, measured
  on an STM32U575 after SYSRESETREQ and NRST, where DDI0553B D1.2.58 and D1.2.64 name only
  `CYCCNTENA` and `MATCH`. The other comparators and a `CYCCNT` that counts, which continues from
  its value, are inferred. On a Cortex-M4 `DWT_CTRL.CYCCNTENA` survives and `CYCCNT` counts again
  from 0, `DWT_COMP0`, `DWT_MASK0` and `FPB_COMP0` reset, measured on an STM32L476 NUCLEO-L476RG,
  where DDI0403E C1.8.6 and DDI0439B Table 9-1 give the DWT no power-on-only reset. The other `DWT`
  words of a Cortex-M4 reset on every kind, inferred. A Cortex-M3 resets every `DWT` word on every
  kind, inferred. The `DEMCR` DebugMonitor bits reset on every kind, inferred: DDI0553B B1.1 RLQYD
  retains a defined Cold reset value and says nothing of an UNKNOWN one. The STM32L4 and STM32L1
  retention rests on DDI0403E, the Cortex-M4 TRM, DDI0439B Table 8-4, marks only `DFSR` as reset by
  a power-on reset alone.
- On a Cortex-M4 and M3 `ITM_LSR` reads 1, SLI, with SLK 0, and 3 with SLK set. A privileged write
  of 0xC5ACCE55 to `ITM_LAR` clears SLK and any other value sets it, a narrow write too,
  inferred, and an unprivileged write to `ITM_LAR` is ignored. A set SLK drops a write to
  `ITM_TCR`, measured on an STM32L476 NUCLEO-L476RG in one sequence that was not repeated. It
  drops a write to `ITM_TER` and `ITM_TPR` too, inferred from the CoreSight lock, and the
  stimulus ports stay open, unmeasured.
  The Cortex-M3 follows the Cortex-M4, inferred. SLK survives the software and pin resets,
  measured, and the other warm kinds, inferred. Power-on and brown-out clear it, inferred. A host
  access stands for a debugger: it reads `ITM_LSR` as 0 and its `ITM_LAR` write changes nothing,
  DDI0553B D1.2.149 and D1.2.150 make both RAZ/WI to a debugger, inferred for the Cortex-M4 and
  M3, whose TRMs list neither register and whose DDI0403E Table D1-2 lists both with no debugger
  rule. A host write to `ITM_TCR`, `ITM_TER` and `ITM_TPR` lands while SLK is set, inferred: the
  lock disables memory mapped writes, D1.2.149, and a debugger sees the lock as absent. A DMA master
  has no route to the private peripheral bus on silicon and the model serves its ITM access as a
  CPU access that obeys and reads SLK, both inferred. A Cortex-M33 reads `ITM_LSR` as 0, measured
  on an STM32U575, and `ITM_LAR` has no effect, inferred. `ITM_TCR` keeps the written value over a
  reset, where the STM32L476 reads bit 23, BUSY, set.

## Instances a package drops

A CubeMX part file lists the IPs its package brings out. An SVD instance that the part's file
leaves out takes the IP name and version of the die reference, the part of the same die and SVD
with the most bonded GPIO pins, then the largest flash, then the first RefName. The instance then
gets that IP's patches and built-in model, as on the reference. UART5 and SAI2 on the STM32U575
and U585 C packages and SPI4, UART8 and USART10 on the 64-pin STM32H5 parts are such instances.

- This rule is inferred from the die. Its supporting reading is on a STM32U575ZITxQ, an LQFP144
  that bonds no port I pin, where `GPIOI_MODER` reads 0x0000FFFF with `GPIOIEN` set, the reset
  value of the 8 pins of port I: an unbonded block keeps its registers. The same part, measured
  2026-11-17, reads `DBGMCU_IDCODE` 0x30016482, FLASHSIZE 2048 KB and PACKAGE 0x520C, a flash read
  at 0x081FFFF0 and a bus error at 0x08200000, SRAM3 ending at 0x200BFFFC and SRAM4 at 0x28003FFC
  with a bus error on the next word of each, all as the shipped description has them.
- An instance that no part of the die and SVD lists keeps the SVD group as its IP and an empty
  version, and has no model.
