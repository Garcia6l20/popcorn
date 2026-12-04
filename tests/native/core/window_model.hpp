#pragma once

#include <popcorn/core/errors.hpp>
#include <popcorn/core/window.hpp>
#include <popcorn/periph/firewall.hpp>
#include <popcorn/periph/model.hpp>

#include "../support/inert_model.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace popcorn::testing
{
/** @brief A model that declares windows from its factory and keeps them and its context. */
class window_declarer final : public inert_model
{
public:
  /**
   * @brief Declares @p requests in order.
   * @param ctx Context of the model, kept.
   * @param requests Windows to declare.
   */
  window_declarer(periph::model_context& ctx, std::vector<core::window_request> const& requests)
      : context{&ctx}
  {
    for(auto const& request : requests)
    {
      windows.push_back(&ctx.declare_window(request));
    }
  }

  /** @brief Context the model was built with. */
  periph::model_context* context{};
  /** @brief The windows, in declaration order. */
  std::vector<core::device_window*> windows;
};

/**
 * @brief Factory of a window_declarer.
 * @param requests Windows the model declares.
 * @param made Receives the model, null when @p returns_model is false.
 * @param returns_model Whether the factory returns the model after declaring.
 */
inline auto declaring(
    std::vector<core::window_request> requests,
    window_declarer**                 made          = nullptr,
    bool                              returns_model = true) -> periph::model_factory
{
  return [requests = std::move(requests), made, returns_model](
             periph::model_context& ctx, peripheral_desc const&) -> std::shared_ptr<periph::model> {
    auto model = std::make_shared<window_declarer>(ctx, requests);
    if(made != nullptr)
    {
      *made = returns_model ? model.get() : nullptr;
    }
    if(not returns_model)
    {
      return nullptr;
    }
    return model;
  };
}

/**
 * @brief A model that declares windows, claims `DATA` and runs a hook on each write of it, and
 *        counts the stores of a routed window it serves.
 */
class window_gater final : public inert_model
{
public:
  /**
   * @brief Declares @p requests in order.
   * @param ctx Context of the model, kept.
   * @param requests Windows to declare.
   */
  window_gater(
      periph::model_context&                   ctx,
      std::vector<core::window_request> const& requests,
      bool                                     with_firewall = false,
      bool                                     filtering     = false)
  {
    context = &ctx;
    for(auto const& request : requests)
    {
      windows.push_back(&ctx.declare_window(request));
    }
    firewall.filtering = filtering;
    if(with_firewall)
    {
      ctx.install_firewall(firewall);
    }
  }

  /** @brief A firewall that counts the memory calls it receives and keeps their attributes,
   * filtering memory only when asked. */
  struct counting_firewall final : periph::bus_firewall
  {
    auto check_peripheral(std::size_t, bus_attrs, arch::memory_op) -> periph::bus_verdict override
    {
      return periph::bus_verdict::allow;
    }

    [[nodiscard]] auto filters_memory() const -> bool override
    {
      return filtering;
    }

    auto memory_page(address at, std::uint32_t, address, bus_attrs attrs, arch::memory_op op)
        -> periph::page_verdict override
    {
      ++page_calls;
      page_attrs.push_back({at, attrs, op});
      return at >= page_from ? page : periph::page_verdict{};
    }

    auto check_memory(address at, std::uint8_t, bus_attrs attrs, arch::memory_op op)
        -> periph::bus_verdict override
    {
      ++memory_calls;
      memory_attrs.push_back({at, attrs, op});
      if(at >= deny_first
         and at < deny_end
         and (op == arch::memory_op::write ? deny_writes : deny_reads))
      {
        if(throws)
        {
          throw model_error("FIREWALL", "", at);
        }
        return verdict;
      }
      return periph::bus_verdict::allow;
    }

    /** @brief First address check_memory refuses. */
    address deny_first{};
    /** @brief End of the refused range. */
    address deny_end{};
    /** @brief Whether loads of the range are refused. */
    bool deny_reads{};
    /** @brief Whether stores of the range are refused. */
    bool deny_writes{};
    /** @brief What a refusal returns. */
    periph::bus_verdict verdict{periph::bus_verdict::bus_error};
    /** @brief Whether a refusal throws model_error instead of returning verdict. */
    bool throws{};
    /** @brief What memory_page returns for a page at or above page_from. */
    periph::page_verdict page{};
    /** @brief First page address memory_page returns page for. */
    address page_from{};

    /** @brief Whether filters_memory() is true, read when the machine installs its hooks. */
    bool filtering{};

    /** @brief One memory call: the address, the attributes and the operation it was given. */
    struct call
    {
      address         at{};
      bus_attrs       attrs{};
      arch::memory_op op{};
    };

    /** @brief Calls of memory_page. */
    int page_calls{};
    /** @brief Calls of check_memory. */
    int memory_calls{};
    /** @brief Every memory_page call, in order. */
    std::vector<call> page_attrs;
    /** @brief Every check_memory call, in order. */
    std::vector<call> memory_attrs;
  };

  /** @brief Context the model was built with. */
  periph::model_context* context{};

  /** @brief Schedules the event that calls on_timer.
   * @param after_ps Picoseconds from now. */
  void arm(std::uint64_t after_ps)
  {
    context->events.schedule_at(vtime{context->clock.time().ps + after_ps}, 0, 0, context->clock);
  }

  void on_event(std::uint32_t, std::uint64_t) override
  {
    ++events;
    if(on_timer)
    {
      on_timer(*this);
    }
  }

  void reset(periph::register_file&, reset_kind) override
  {
    ++resets;
    if(on_reset)
    {
      on_reset(*this);
    }
  }

  void load(std::span<std::byte const>) override
  {
    ++restores;
    if(on_restore)
    {
      on_restore(*this);
    }
  }

  /** @brief Called by every reset of the model. */
  std::move_only_function<void(window_gater&)> on_reset;
  /** @brief Resets seen. */
  int resets{};
  /** @brief Called by every load of the model, at a restore. */
  std::move_only_function<void(window_gater&)> on_restore;
  /** @brief Loads seen. */
  int restores{};

  /** @brief Called by the scheduled event. */
  std::move_only_function<void(window_gater&)> on_timer;
  /** @brief Events seen. */
  int events{};

  /** @brief The firewall installed when asked for. */
  counting_firewall firewall{};

  [[nodiscard]] auto claims() const -> std::vector<std::string> override
  {
    return {"DATA"};
  }

  auto on_write(
      periph::register_file&,
      std::uint32_t,
      std::uint8_t,
      std::uint32_t,
      std::uint32_t,
      periph::access_ctx) -> std::expected<void, bus_error> override
  {
    ++data_writes;
    if(on_data_write)
    {
      on_data_write(*this);
    }
    return {};
  }

  auto on_memory_write(
      region_desc const&,
      address            addr,
      std::uint8_t       size,
      std::uint32_t      value,
      periph::access_ctx ctx) -> std::expected<void, bus_error> override
  {
    ++memory_writes;
    last_store = value;
    store_ctx  = ctx;
    stores.push_back({addr, size, value, ctx.by});
    if(store_error)
    {
      return std::unexpected{*store_error};
    }
    return {};
  }

  void on_memory_read(region_desc const&, address addr, std::uint8_t size, periph::access_ctx ctx)
      override
  {
    loads.push_back({addr, size, 0, ctx.by});
    load_ctx = ctx;
    if(on_load)
    {
      on_load(*this);
    }
  }

  auto on_window_load(
      core::device_window& window,
      address              addr,
      std::uint8_t         size,
      periph::access_ctx   ctx) -> std::optional<std::uint64_t> override
  {
    viewed.push_back({addr, size, 0, ctx.by});
    if(on_view)
    {
      return on_view(*this, window);
    }
    return view_value;
  }

  struct seen_store
  {
    address       addr{};
    std::uint8_t  size{};
    std::uint32_t value{};
    initiator     by{};

    friend auto operator==(seen_store const&, seen_store const&) -> bool = default;
  };

  /** @brief Stores of a routed window the model took, in order. */
  std::vector<seen_store> stores;
  /** @brief Loads reported to the model, in order, value unused. */
  std::vector<seen_store> loads;
  /** @brief Error every routed store returns, when set. */
  std::optional<bus_error> store_error;
  /** @brief Called by every load reported. */
  std::move_only_function<void(window_gater&)> on_load;

  /** @brief Loads of a `notify` view reported to the model, in order, value unused. */
  std::vector<seen_store> viewed;
  /** @brief What on_window_load returns when on_view is empty. */
  std::optional<std::uint64_t> view_value;
  /** @brief Called by every on_window_load, its result returned. */
  std::move_only_function<std::optional<std::uint64_t>(window_gater&, core::device_window&)>
      on_view;

  /** @brief The windows, in declaration order. */
  std::vector<core::device_window*> windows;
  /** @brief Called on every write of `DATA`. */
  std::move_only_function<void(window_gater&)> on_data_write;
  /** @brief Writes of `DATA` seen. */
  int data_writes{};
  /** @brief Stores of a routed window the model took. */
  int memory_writes{};
  /** @brief Value of the last of them. */
  std::uint32_t last_store{};
  /** @brief Context of the last of them. */
  periph::access_ctx store_ctx{};
  /** @brief Context of the last load reported to the model. */
  periph::access_ctx load_ctx{};
};

/**
 * @brief Factory of a window_gater.
 * @param requests Windows the model declares.
 * @param made Receives the model.
 * @param with_firewall Whether the model installs its counting firewall.
 * @param filtering Whether that firewall filters memory.
 */
inline auto gating(
    std::vector<core::window_request> requests,
    window_gater**                    made,
    bool                              with_firewall = false,
    bool                              filtering     = false) -> periph::model_factory
{
  return [requests = std::move(requests), made, with_firewall, filtering](
             periph::model_context& ctx, peripheral_desc const&) -> std::shared_ptr<periph::model> {
    auto model = std::make_shared<window_gater>(ctx, requests, with_firewall, filtering);
    *made      = model.get();
    return model;
  };
}
}
