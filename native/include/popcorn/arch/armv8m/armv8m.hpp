#pragma once

#include <popcorn/arch/arch.hpp>
#include <popcorn/core/description.hpp>
#include <popcorn/export.hpp>

#include <span>

namespace popcorn::arch::armv8m
{
/**
 * @brief Whether the Cortex-M module implements a core: `cpu` CM33, CM4, CM7 or CM3 in this
 *        release. CM0 and CM0PLUS are refused.
 * @param core Core of a part description.
 */
[[nodiscard]] POPCORN_API auto implements(core_desc const& core) -> bool;

/**
 * @brief Registers a machine with TrustZone enabled lists after the core and floating-point
 *        ones: `secure`, then MSP, PSP, CONTROL, PRIMASK, BASEPRI, FAULTMASK, MSPLIM and PSPLIM
 *        of each security state, `_s` Secure then `_ns` Non-secure. Writing `secure` switches
 *        the security state as BXNS does.
 * @return The registers, in list order.
 */
[[nodiscard]] POPCORN_API auto trustzone_registers() noexcept -> std::span<cpu_register const>;

/**
 * @brief Factory of the Cortex-M arch module, for machine construction.
 *
 * The module maps the core's system space, ITM at 0xE0000000, DWT at 0xE0001000, FPB at
 * 0xE0002000 and the SCS at 0xE000E000, 4 KB each, and refuses a description with a peripheral
 * inside them. Unicorn reports WFE and YIELD with pc past the instruction, not at it.
 *
 * Calls follow AAPCS32: `float_abi::soft` passes floating-point values in core registers,
 * `float_abi::hard_double` in s0-s15 and d0-d7 with back-filling, the AAPCS-VFP variant.
 * `float_abi::hard_single` is a RISC-V convention and refused. `call_stack::main` runs the call
 * on MSP, `call_stack::process` on PSP, `call_stack::current` on the stack Thread mode had
 * selected, MSP when paused in a handler. The return sentinel must lie below 0xE0000000, the
 * execute-never system region. A call never changes PRIMASK: a masked call holds back
 * asynchronous exceptions only, SVC and faults stay live. After the call the machine restores the
 * paused registers and module state. SysTick keeps its live phase unless the call reprogrammed
 * it, ticks missed during a masked call are taken as one SysTick, and an IRQ line raised during
 * the call is taken after it.
 *
 * CM33 runs as ARMv8-M Mainline, in the Secure state, with MSPLIM and PSPLIM carried in
 * snapshots and calls. CM4, CM7 and CM3 run as ARMv7-M: EXC_RETURN takes only its six defined
 * values, CCR.STKALIGN resets set and decides the frame alignment, the MPU is PMSAv7 with RBAR
 * and RASR and their aliases, SHCSR has no HARDFAULTACT or NMIACT, and no SFPA is stacked. CM4
 * has FPv4-SP, CM7 FPv5 single or double precision by `core.fpu_double`, CM3 no FPU: no
 * floating-point registers, FPCCR, FPCAR and FPDSCR read 0.
 *
 * Current limitations:
 *
 * - SysTick and DWT CYCCNT count processor cycles derived from executed instructions and the
 *   machine's cycles per instruction. SYST_CSR.CLKSOURCE 0 counts the edges of a divide-by-8
 *   reference that runs free from the last system reset and is not restarted by a SysTick
 *   write: an edge falls at every core cycle count that is a multiple of 8, counted from the
 *   first instruction after the reset, so the first edge after an enable comes 1 to 8 cycles
 *   later. That free-running phase is measured on an STM32U575ZITxQ, 2026-11-17, and inferred
 *   for the other parts. The offset of the grid against the first instruction after the reset is
 *   0, inferred. Cycles per instruction are taken as constant since the reset. CYCCNT keeps
 *   counting through WFI and WFE sleep, where a real core gates it.
 * - A FAULTMASK write at execution priority -1 or higher, CPSID f or MSR FAULTMASK in a HardFault
 *   or NMI handler, takes effect. Silicon ignores it: measured with CPSID f in a HardFault handler
 *   on an STM32U575ZITxQ, 2026-11-17, while MSR FAULTMASK, NMI and ARMv7-M follow DDI0553B and
 *   DDI0403E. A handler of a configurable fault takes the write in the model and on silicon,
 *   measured with CPSID f on an STM32U575ZITxQ.
 * - A guest read of SYST_CVR, SYST_CSR.COUNTFLAG or CYCCNT resolves to the end of the translated
 *   block holding the read, which also ends at a 1 KB page boundary.
 * - A debugger `mem()` read of SYST_CSR clears COUNTFLAG, as a guest read does.
 * - WFE sleeps unless the event register is set or an SEV sits right before it: Unicorn runs SEV
 *   as a NOP, so an SEV elsewhere never wakes a WFE. The event register is set by exception
 *   entry and return, and by an exception going from inactive to pending while SEVONPEND is set
 *   in the SCR of the Security state the exception targets. WFE also wakes on the WFI condition
 *   with PRIMASK, BASEPRI and FAULTMASK respected, where WFI ignores PRIMASK. YIELD runs as a
 *   NOP.
 * - A fault the engine raises as an exception, such as a fetch from the system region or a
 *   stack-limit violation, stops the engine run when it is pended, and the handler is entered at
 *   once in the same slice. An unprivileged access to any block of the private peripheral bus
 *   takes a precise BusFault, DDI0403E B3.1 and DDI0553B B8.2 RNDML, except STIR with
 *   CCR.USERSETMPEND set and the ITM stimulus ports and registers the ITM permits. An
 *   unprivileged read of any other ITM offset reads 0 and a write to one is ignored.
 * - A bus error from a peripheral model, on a read or a write, is reported as IMPRECISERR with no
 *   BFAR, where hardware reports a failed read as a precise error.
 * - Under fault_policy::stop, an IMPRECISERR that cannot preempt is pended, and its BusFault or
 *   HardFault escalation stops the run at entry with the fault's class and address and the CFSR
 *   and HFSR at entry. Clearing the pending exception first drops the stop. A second such
 *   fault that pends another exception while the first is pending stops the run at once.
 * - With CCR.BFHFNMIGN set, a precise data BusFault raised while NMI or HardFault is active in
 *   the access's security state, or its FAULTMASK is set, sets PRECISERR, BFARVALID and BFAR and
 *   completes the instruction without the access, DDI0553B E2.1.294: base register write-back
 *   applies, a load leaves the registers from the faulting access on unchanged, where the
 *   architecture makes them UNKNOWN, and a store writes nothing from the faulting access on. A
 *   load or store multiple ends at the faulting access, where silicon makes the remaining ones.
 * - MSPLIM and PSPLIM survive a register-list restore and a call, only `reset()` clears them.
 *   Exception entry stacking below the limit of the stack it pushes to, MSPLIM in Handler mode or
 *   Thread mode on MSP, PSPLIM in Thread mode on PSP, stops with a UsageFault STKOF and leaves
 *   the exception pending, where hardware stacks down to the limit and takes the UsageFault.
 * - Lockup and the INVSTATE fault stop the run under every fault policy. Without TrustZone, or
 *   under fault_policy::stop, the INVPC, UNSTKERR, STKERR, STKOF on entry and VECTTBL faults stop
 *   it too, and so does the NOCP of an exception entry over a floating-point context or of a
 *   return to an extended frame when CPACR denies CP10.
 * - With TrustZone and fault_policy::enter_handler, the integrity faults of an exception return,
 *   SFSR.INVER, SFSR.INVIS, UFSR.INVPC, SFSR.AUVIOL and BFSR.UNSTKERR on the frame, and the NOCP of
 *   a return with EXC_RETURN.FType 0, in the returning state when its CPACR denies CP10, else
 *   UFSR_S.NOCP for a return to Non-secure with NSACR.CP10 0, are taken as exceptions on the frame
 *   left in place, the returning exception deactivated first. The entry faults SFSR.AUVIOL and
 *   UFSR.STKOF of the stacked frame set the stack pointer to the frame or to the limit, store
 *   nothing, and are taken as derived exceptions, the higher of the derived and the original
 *   exception first, the other pended. BFSR.STKERR and the UFSR_S.NOCP of a Non-secure entry with
 *   NSACR.CP10 0 are derived the same way, NOCP after a basic frame with no floating-point
 *   registers. A NOCP entry whose frame also takes AUVIOL, STKERR or STKOF sets UFSR_S.NOCP and
 *   takes the frame's fault. An entry over a floating-point context whose background CPACR denies
 *   CP10 allocates the extended frame, stores and clears no floating-point register, and takes the
 *   NOCP of the background state as a derived exception. A Non-secure floating-point instruction
 *   that CPACR_NS denies raises UFSR_NS.NOCP, one that CPACR_NS allows and NSACR.CP10 denies raises
 *   UFSR_S.NOCP. A failed vector fetch takes HFSR.VECTTBL HardFault on the stacked frame, Secure
 *   for a Non-secure slot in Secure memory, else in the state of the exception being fetched.
 *   Lockup, a STKOF of the additional state context alone and a fault while taking the derived
 *   exception still stop. The registers keep their values from before the faulting return.
 * - The floating-point context is stacked at exception entry, never lazily: FPCCR and FPCAR are
 *   storage. FPDSCR is storage too, the engine builds new floating-point contexts from its own
 *   defaults.
 * - Spin detection tracks one loop per exception level. It counts one level too few after an SVC,
 *   or a fault the engine raises as an exception, taken while already in Handler mode, until the
 *   level returns to Thread mode. After such an SVC returns, the handler's loop is tracked on the
 *   level of the loop it interrupted, whose tracking restarts once per such SVC. A hung handler
 *   loop that issues SVCs is still reported. The count errs low: a spin may go undetected, never
 *   falsely reported.
 * - CM7: CCR.IC, CCR.DC and CCR.BP are storage. The cache maintenance registers, CCSIDR and
 *   CSSELR read 0 and ignore writes. The DWT lock access register is ignored and CYCCNT is always
 *   writable.
 * - ARMv7-M: a return to Thread mode with other exceptions active and CCR.NONBASETHRDENA clear
 *   is not refused with INVPC. `msr` to MSPLIM or PSPLIM is ignored, not an undefined
 *   instruction.
 * - A debugger `mem()` write to STIR is judged by the privilege of the paused core: while it is
 *   in unprivileged Thread mode with CCR.USERSETMPEND clear, the write pends nothing.
 * - A debugger `mem()` access to the system space that fails outside a slice returns 0, and the
 *   next `run_slice` rethrows the failure.
 *
 * @return A factory whose call throws config_error naming `core.cpu` for a core the module does
 *         not implement, or `core.revision` for a revision not spelled `rNpM`.
 */
[[nodiscard]] POPCORN_API auto factory() -> arch_factory;

/**
 * @brief The Thumb code analysis for coverage reports: the engine's 1 KiB page and 512
 *        instruction block limits, IT predication, UDF as a trap.
 * @return A static object, valid for the whole process.
 */
[[nodiscard]] POPCORN_API auto analysis() noexcept -> code_analysis const&;

/**
 * @brief Registers this module with arch::register_arch under the name "armv8m", with
 *        implements(), factory() and analysis() for ELF machine EM_ARM. Only the first call
 *        registers.
 */
POPCORN_API void register_builtin();
}
