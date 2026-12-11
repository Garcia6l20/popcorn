#pragma once

#include "profile.hpp"
#include "state.hpp"

#include <popcorn/core/types.hpp>

#include <cstdint>
#include <optional>

namespace popcorn::arch::armv8m
{
/** @brief Base address of the TPIU, a 4 KB debug block. */
inline constexpr address tpiu_base = 0xE004'0000;

/** @brief Size of the TPIU block. */
inline constexpr std::uint32_t tpiu_size = 0x1000;

/** @brief Value of an ITM_LAR write that clears the ITM software lock, CoreSight lock access. */
inline constexpr std::uint32_t tpiu_lock_key = 0xC5AC'CE55;

/**
 * @brief Whether the TPIU model serves an access to @p addr of @p size bytes on @p core. A
 *        register is served for an aligned word access only, and only on a core whose manual
 *        lists it: the Cortex-M33, M4 and M3. The Cortex-M33 serves TPIU_SSPSR, TPIU_PSCR,
 *        TPIU_DEVID, TPIU_DEVTYPE, TPIU_PIDR2 and TPIU_PIDR3 too, which RM0456 75.10.1 and RM0481
 *        66.10.1 list. The Cortex-M4 serves TPIU_DEVID and TPIU_DEVTYPE too.
 *        TPIU_DEVTYPE is 0x11, Cortex-M4 r0p1 TRM Table 11-1. TPIU_DEVID is 0xCA1, where Table
 *        11-1 prints 0xCA0 or 0xCA1, measured on an STM32L476 NUCLEO-L476RG and on an STM32U575
 *        NUCLEO-U575ZI-Q. TPIU_PSCR: RM0456 75.10.1 and RM0481 66.10.1 give PSCOUNT[12:0] and reset
 *        0. The chip holds 5 bits, measured on an STM32U575 (0xFFFFFFFF reads 0x1F), so the board
 *        wins over the manual there. The reset 0xA is inferred: the record reads 0xA at the start
 *        of a session, a state a reset and a state left by earlier use cannot be told apart in.
 *        The STM32H5 takes both through the same core, inferred.
 */
[[nodiscard]] auto tpiu_serves(profile const& core, address addr, std::uint8_t size) noexcept
    -> bool;

/**
 * @brief Value of a served TPIU register, empty when the access is not served. A CPU access made
 *        unprivileged is not served. TPIU_LAR and TPIU_LSR read 0 to every access and a TPIU_LAR
 *        write changes nothing. Measured: a privileged Cortex-M4 read of TPIU_LSR gives 0 after a
 *        write of 0 and after a write of the key to TPIU_LAR on an STM32L476 NUCLEO-L476RG. The
 *        TPIU_LAR read, any other TPIU_LAR value, the Cortex-M33 and M3 and every debugger read
 *        are inferred, no STM32U575 job reads TPIU_LSR. While DEMCR.TRCENA is clear every register
 *        reads 1 on a Cortex-M33, measured on an STM32U575 NUCLEO-U575ZI-Q at TPIU_SPPR, TPIU_ACPR,
 *        TPIU_PSCR, TPIU_FFCR, TPIU_CSPSR and TPIU_DEVID and inferred for TPIU_SSPSR, TPIU_FFSR,
 *        TPIU_LAR, TPIU_LSR, the ID words and the STM32H5, and 0 on a Cortex-M4 or M3, RM0351
 *        48.17.9 and RM0038 30.17.9.
 */
[[nodiscard]] auto tpiu_read(
    profile const&   core,
    scs_state const& scs,
    address          addr,
    std::uint8_t     size,
    bus_attrs        attrs) noexcept -> std::optional<std::uint32_t>;

/**
 * @brief Writes a served TPIU register.
 * @return False when the access is not served, a CPU access made unprivileged included. A write
 *         is dropped while DEMCR.TRCENA is clear.
 */
auto tpiu_write(
    profile const& core,
    scs_state&     scs,
    address        addr,
    std::uint8_t   size,
    std::uint32_t  value,
    bus_attrs      attrs) noexcept -> bool;

/**
 * @brief Whether the debug domain keeps its state over a reset of kind @p kind. The TPIU, the
 *        ITM_TER, ITM_TPR and ITM_TCR words and the DEMCR bits that debug_domain_keep() lists sit
 *        in it: a value the architecture defines for a Cold reset is retained over a Warm reset,
 *        DDI0553B B1.1 and D1.2.37, D1.2.160 to D1.2.162, D1.2.257 and D1.2.267, and DDI0403E
 *        C1.6.5 and C1.7, whose reset values apply to a power-on reset only. Only a power-on or
 *        brown-out reset clears it. Inferred: no local manual names the STM32 reset sources.
 */
[[nodiscard]] auto debug_domain_retained(reset_kind kind) noexcept -> bool;

/**
 * @brief Copies the retained debug domain words of @p from into @p to: the TPIU words,
 *        ITM_TER, ITM_TPR, ITM_TCR and the DEMCR bits a Cold reset alone clears. On a
 *        Cortex-M33 these are TRCENA, VC_SFERR, VC_HARDERR, VC_INTERR, VC_BUSERR, VC_STATERR,
 *        VC_CHKERR, VC_NOCPERR, VC_MMERR and VC_CORERESET, DDI0553B D1.2.37. On a Cortex-M4 and
 *        M3 the same without VC_SFERR, DDI0403E C1.6.5. The DebugMonitor bits UMON_EN, MON_REQ,
 *        MON_STEP, MON_PEND and MON_EN and the SDME flag reset on a Warm reset. On a Cortex-M33
 *        DWT_CTRL.CYCCNTENA and DWT_FUNCTIONn.MATCH stay too, the fields DDI0553B D1.2.58 and
 *        D1.2.64 reset to zero on a Cold reset. The DWT_COMPn values, the other DWT_FUNCTIONn
 *        fields and DWT_CYCCNT stay as well, measured on an STM32U575 NUCLEO-U575ZI-Q for
 *        DWT_COMP0, DWT_COMP1, DWT_FUNCTION0, DWT_FUNCTION1 and a stopped DWT_CYCCNT after
 *        SYSRESETREQ and NRST, where DDI0553B B1.1 RLQYD says nothing of an UNKNOWN Cold reset
 *        value. The other comparators are inferred, and so is a counting DWT_CYCCNT, which
 *        continues from its value. On a Cortex-M4 DWT_CTRL.CYCCNTENA stays, measured on an
 *        STM32L476 NUCLEO-L476RG, where DDI0403E C1.8.6 and DDI0439B Table 9-1 give the DWT
 *        registers no power-on-only reset, and every other DWT word resets, DWT_COMP0 and
 *        DWT_MASK0 measured, the rest inferred. A Cortex-M3 clears every DWT word on every kind,
 *        inferred. On a Cortex-M4 and M3 the ITM software lock stays. The FPB has no state.
 */
void debug_domain_keep(profile const& core, scs_state& to, scs_state const& from) noexcept;

/** @brief Sets the TPIU words of @p scs to their reset values. */
void tpiu_reset(scs_state& scs) noexcept;
}
