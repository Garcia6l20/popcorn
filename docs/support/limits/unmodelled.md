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
- The core serves the TPIU registers `CSPSR`, `ACPR`, `SPPR`, `FFSR`, `FFCR`, `LAR`, `LSR`,
  `PIDR0`, `PIDR1`, `PIDR4` to `PIDR7`, `CIDR0` to `CIDR3`, on a Cortex-M4 `DEVID` and `DEVTYPE`
  and, on a Cortex-M33, `SSPSR`, `DEVID`, `DEVTYPE`, `PIDR2` and `PIDR3` too, for a privileged
  32-bit aligned firmware access and for a host access. The registers store the written values
  and nothing is sent on SWO. `LAR` and `LSR` read 0 to a host access. The lock is state only: a
  write to `SPPR` lands while it is set.
  The lock registers and their reset state are inferred, and so is the Cortex-M4 `DEVID` value
  0xCA1, which follows from the ETM of RM0351 48.1 and which no manual states. `CSPSR` stores any word, as the Cortex-M33
  TRM and DDI0553B D1.2.251 say, inferred, the STM32U5 and STM32H5 reference manuals mark it
  read-only. The claim tag registers are not modelled.
- On the STM32L1 and STM32L4 the served TPIU registers read 0 and drop writes while
  `DEMCR.TRCENA` is clear, RM0038 30.17.9 and RM0351 48.17.9. The STM32U5 and STM32H5 TPIU is not
  gated, inferred: RM0456 75.10, RM0481 66.10 and DDI0553B state no such rule.
- The TPIU registers and lock, `ITM_TER`, `ITM_TPR`, `ITM_TCR`, and the `DEMCR` bits a Cold reset
  alone clears, `TRCENA` and the `VC_*` bits, survive every reset kind but power-on and brown-out,
  the software, pin, watchdog, window watchdog, low-power exit and option-load resets included,
  inferred from the Cold and Warm reset rule of DDI0553B B1.1 and DDI0403E C1.6.5. On a
  Cortex-M33 `DWT_CTRL.CYCCNTENA` and `DWT_FUNCTIONn.MATCH` survive too, DDI0553B D1.2.58 and
  D1.2.64, and `CYCCNT` restarts from 0. The `DEMCR` DebugMonitor bits, the other `DWT` fields
  and the counters reset on every kind, inferred: DDI0553B B1.1 RLQYD retains a defined Cold reset
  value and says nothing of an UNKNOWN one. Every `DWT` register of a Cortex-M4 and M3 resets on
  every kind too, inferred, DDI0403E C1.8.6 and DDI0439B Table 9-1. The STM32L4 and STM32L1
  retention rests on DDI0403E, the Cortex-M4 TRM, DDI0439B Table 8-4, marks only `DFSR` as reset
  by a power-on reset alone.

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
