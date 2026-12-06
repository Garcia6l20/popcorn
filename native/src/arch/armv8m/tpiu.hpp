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

/** @brief Value of a TPIU_LAR write that clears the software lock, CoreSight lock access. */
inline constexpr std::uint32_t tpiu_lock_key = 0xC5AC'CE55;

/**
 * @brief Whether the TPIU model serves an access to @p addr of @p size bytes on @p core. A
 *        register is served for an aligned word access only, and only on a core whose manual
 *        lists it: the Cortex-M33, M4 and M3. The Cortex-M33 serves TPIU_SSPSR, TPIU_DEVID,
 *        TPIU_DEVTYPE, TPIU_PIDR2 and TPIU_PIDR3 too, whose values RM0456 and RM0481 state. The
 *        Cortex-M4 serves TPIU_DEVID and TPIU_DEVTYPE too. TPIU_DEVTYPE is 0x11, Cortex-M4 r0p1
 *        TRM Table 11-1. TPIU_DEVID is 0xCA1, inferred: Table 11-1 prints 0xCA0 or 0xCA1 and
 *        RM0351 48.1 and 48.15 give the L47x and L48x an ETM, which sets bit 0, no manual states
 *        the value.
 */
[[nodiscard]] auto tpiu_serves(profile const& core, address addr, std::uint8_t size) noexcept
    -> bool;

/**
 * @brief Value of a served TPIU register, empty when the access is not served. A CPU access made
 *        unprivileged is not served. TPIU_LAR reads 0 and TPIU_LSR reads 0 to a debugger. On a
 *        Cortex-M4 or M3 every register reads 0 while DEMCR.TRCENA is clear, RM0351 48.17.9 and
 *        RM0038 30.17.9.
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
 *         is dropped on a Cortex-M4 or M3 while DEMCR.TRCENA is clear.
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
 * @brief Copies the retained debug domain words of @p from into @p to: the TPIU words and the
 *        lock, ITM_TER, ITM_TPR, ITM_TCR and the DEMCR bits a Cold reset alone clears. On a
 *        Cortex-M33 these are TRCENA, VC_SFERR, VC_HARDERR, VC_INTERR, VC_BUSERR, VC_STATERR,
 *        VC_CHKERR, VC_NOCPERR, VC_MMERR and VC_CORERESET, DDI0553B D1.2.37. On a Cortex-M4 and
 *        M3 the same without VC_SFERR, DDI0403E C1.6.5. The DebugMonitor bits UMON_EN, MON_REQ,
 *        MON_STEP, MON_PEND and MON_EN and the SDME flag reset on a Warm reset. On a Cortex-M33
 *        DWT_CTRL.CYCCNTENA and DWT_FUNCTIONn.MATCH stay too, the fields DDI0553B D1.2.58 and
 *        D1.2.64 reset to zero on a Cold reset. The DWT_COMPn values, the other DWT_FUNCTIONn
 *        fields, DWT_CYCCNT and the other counters reset to an UNKNOWN value on a Cold reset.
 *        DDI0553B B1.1 RLQYD retains a defined Cold reset value over a Warm reset and says
 *        nothing of an UNKNOWN one, so they take the reset value 0 on every kind, inferred.
 *        DDI0403E C1.8.6 and DDI0439B Table 9-1 give the DWT registers of a Cortex-M4 and M3 no
 *        power-on-only reset, so they clear on every kind, inferred. The FPB has no state.
 */
void debug_domain_keep(profile const& core, scs_state& to, scs_state const& from) noexcept;

/** @brief Sets the TPIU words of @p scs to their reset values, TPIU_LSR locked. */
void tpiu_reset(scs_state& scs) noexcept;
}
