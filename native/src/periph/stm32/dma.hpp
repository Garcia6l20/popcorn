#pragma once

#include <popcorn/periph/model.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace popcorn::periph::stm32
{
/**
 * @brief What happened to a request line besides a change of its level, told by a requester that
 *        wants its controller to remember it. Only the USART receive request sends them.
 */
enum class request_event : std::uint8_t
{
  /** @brief A received word reached the head of the receive buffer. */
  loaded,
  /** @brief The CPU read the data register while the request level was high. */
  read_by_cpu,
  /** @brief The requester withdrew its request by clearing the DMA enable. */
  dropped,
  /** @brief The requester reset the state behind its request. */
  cleared,
};

/**
 * @brief A model that serves DMA requests, such as GPDMA1 or LPDMA1, found through the machine's
 *        peers. Each controller numbers its requests on its own.
 */
class dma_controller
{
public:
  /** @brief Creates the interface. */
  dma_controller() = default;
  /** @brief Not copyable. */
  dma_controller(dma_controller const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(dma_controller const&) -> dma_controller& = delete;
  /** @brief Not movable. */
  dma_controller(dma_controller&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(dma_controller&&) -> dma_controller& = delete;

  /**
   * @brief A request line changed level. Never transfers inside the call: the requester is
   *        inside its own register callback.
   * @param request Request number, the value of the channel's request selection field.
   * @param level New level.
   */
  virtual void on_request(std::uint32_t request, bool level) = 0;

  /**
   * @brief A request line event, sent before the level change of the same evaluation. Never
   *        transfers inside the call. The default ignores it, so a requester that never sends
   *        events leaves the controller as it is.
   * @param request Request number.
   * @param event What happened.
   */
  virtual void on_request_event(std::uint32_t request, request_event event)
  {
    static_cast<void>(request);
    static_cast<void>(event);
  }

  /**
   * @brief Request number of a signal on this controller.
   * @param signal Signal name as the reference manual spells it, such as `usart1_tx_dma`.
   * @return The number, empty when the controller serves no such signal.
   */
  [[nodiscard]] virtual auto request_of(std::string_view signal) const
      -> std::optional<std::uint32_t> = 0;

protected:
  /** @brief Destroys the interface, only through its model. */
  ~dma_controller() = default;
};

/**
 * @brief A model that issues DMA requests and must know when a channel serving it finishes a
 *        burst or ends, found by the controller through the machine's peers.
 */
class dma_requester
{
public:
  /** @brief Creates the interface. */
  dma_requester() = default;
  /** @brief Not copyable. */
  dma_requester(dma_requester const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(dma_requester const&) -> dma_requester& = delete;
  /** @brief Not movable. */
  dma_requester(dma_requester&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(dma_requester&&) -> dma_requester& = delete;

  /**
   * @brief A hardware-requested channel completed its last transfer, its TC with LLR = 0. Called
   *        from a controller event or the core hold, never inside a requester's register
   *        callback. A request number means something only on its controller: the requester
   *        matches the pair, see dma_signal::carries().
   * @param by Controller of the channel.
   * @param request Request number of the channel on @p by, its request selection field.
   */
  virtual void transfer_completed(dma_controller const& by, std::uint32_t request) = 0;

  /**
   * @brief A hardware-requested channel of @p by finished one burst for @p request. Called from
   *        a controller event or the core hold, never inside a requester's register callback.
   *        The requester drops that request if the burst served it. The default ignores it, for
   *        requesters whose request follows their own flags.
   * @param by Controller of the channel.
   * @param request Request number of the channel on @p by, its request selection field.
   */
  virtual void acknowledged(dma_controller const& by, std::uint32_t request)
  {
    static_cast<void>(by);
    static_cast<void>(request);
  }

  /**
   * @brief Whether acknowledged() can act on @p request of @p by. The controller calls
   *        acknowledged() only on requesters that answer true, found once per request and kept
   *        for the machine's life. A requester that overrides acknowledged() must override this
   *        too, with the same match test, or its acknowledged() is never called. The default
   *        answers false.
   * @param by Controller of the channel.
   * @param request Request number of the channel on @p by.
   */
  [[nodiscard]] virtual auto acknowledges(dma_controller const& by, std::uint32_t request) -> bool
  {
    static_cast<void>(by);
    static_cast<void>(request);
    return false;
  }

  /**
   * @brief A hardware-requested channel of @p by moved the last but one item of its count, the
   *        EOT_1 signal of RM0038 26.3.7. Called from a controller event, never inside a
   *        requester's register callback, by the STM32L1 classic DMA. The default ignores it.
   * @param by Controller of the channel.
   * @param request Request number of the channel on @p by.
   */
  virtual void last_but_one(dma_controller const& by, std::uint32_t request)
  {
    static_cast<void>(by);
    static_cast<void>(request);
  }

  /**
   * @brief A hardware-requested channel of @p by moved the last item of its count, at the end of
   *        a normal channel and at each reload of a circular one. Called from a controller event
   *        or the core hold, never inside a requester's register callback, by the STM32L1
   *        classic DMA. The default ignores it.
   * @param by Controller of the channel.
   * @param request Request number of the channel on @p by.
   */
  virtual void count_ended(dma_controller const& by, std::uint32_t request)
  {
    static_cast<void>(by);
    static_cast<void>(request);
  }

protected:
  /** @brief Destroys the interface, only through its model. */
  ~dma_requester() = default;
};

/** @brief The DMA requesters of a machine, found once among its peers in their order. */
struct dma_requester_list
{
  /** @brief Requesters found, empty until resolve() sees a peer. */
  std::vector<dma_requester*> found;
  /** @brief Whether found holds the peers' requesters. */
  bool resolved{};

  /**
   * @brief The requesters among @p peers. The first call that sees a peer collects them.
   * @param peers Peers of the machine.
   * @return The requesters, in peer order.
   */
  [[nodiscard]] auto resolve(peer_directory const& peers) -> std::span<dma_requester* const>
  {
    if(not resolved and not peers.all().empty())
    {
      resolved = true;
      for(auto* const peer : peers.all())
      {
        if(auto* const requester = dynamic_cast<dma_requester*>(peer); requester != nullptr)
        {
          found.push_back(requester);
        }
      }
    }
    return found;
  }

  /**
   * @brief The requesters among @p peers that acknowledge @p request of @p by, in peer order,
   *        found on the first call for each request. The routing is fixed for the machine's
   *        life, so the result needs no rebuild at reset or snapshot restore. A requester called
   *        through the returned span may reach acknowledging() for another request. Each entry
   *        owns its list and no entry is erased, so growing the index leaves the span in use
   *        valid.
   * @param peers Peers of the machine.
   * @param by Controller that owns this list.
   * @param request Request number on @p by.
   * @return The requesters, empty until a peer exists.
   */
  [[nodiscard]] auto
      acknowledging(peer_directory const& peers, dma_controller const& by, std::uint32_t request)
          -> std::span<dma_requester* const>
  {
    if(auto const hit = std::ranges::find(index, request, &entry::request); hit != index.end())
    {
      return hit->requesters;
    }
    auto const all = resolve(peers);
    if(not resolved)
    {
      return {};
    }
    auto& added = index.emplace_back(entry{.request = request, .requesters = {}});
    for(auto* const requester : all)
    {
      if(requester->acknowledges(by, request))
      {
        added.requesters.push_back(requester);
      }
    }
    return added.requesters;
  }

private:
  struct entry
  {
    std::uint32_t               request;
    std::vector<dma_requester*> requesters;
  };

  std::vector<entry> index;
};
}
