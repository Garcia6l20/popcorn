#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>

#include "../support/inert_model.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace periph = popcorn::periph;
using popcorn::icount;
using popcorn::reset_kind;
using popcorn::stop_reason;
using popcorn::testing::m33;
using popcorn::testing::sym;
using fixture = popcorn::testing::machine_fixture<>;

class hidden final : public popcorn::testing::inert_model
{
public:
  explicit hidden(periph::model_context& ctx) : ctx_{ctx}
  {}

  void reset(periph::register_file&, reset_kind kind) override
  {
    ++resets;
    last = kind;
  }

  void on_event(std::uint32_t, std::uint64_t payload) override
  {
    fired.push_back(payload);
  }

  void save(std::vector<std::byte>& out) const override
  {
    out.push_back(static_cast<std::byte>(value));
  }

  void load(std::span<std::byte const> in) override
  {
    value = static_cast<std::uint8_t>(in.front());
    ++loads;
  }

  void arm(std::uint64_t payload, std::uint64_t after_ps)
  {
    ctx_.events.schedule_at(
        popcorn::vtime{ctx_.clock.time().ps + after_ps}, 0, payload, ctx_.clock);
  }

  int                        resets = 0;
  int                        loads  = 0;
  std::uint8_t               value  = 0;
  reset_kind                 last{};
  std::vector<std::uint64_t> fired;

private:
  periph::model_context& ctx_;
};

auto options_with(hidden*& made) -> core::machine_options
{
  core::machine_options options;
  options.hidden_models.emplace(
      "HIDDEN",
      [&made](periph::model_context& ctx, popcorn::peripheral_desc const& desc)
          -> std::shared_ptr<periph::model> {
        CHECK(desc.name == "HIDDEN");
        CHECK(desc.registers.empty());
        CHECK(desc.size == 0);
        auto model = std::make_shared<hidden>(ctx);
        made       = model.get();
        return model;
      });
  return options;
}
}

TEST_CASE("a hidden model attaches once, resets with the machine and answers by name")
{
  hidden* made = nullptr;
  fixture f{m33(), "calls", options_with(made)};
  REQUIRE(made != nullptr);
  CHECK(f.target->model("HIDDEN") == made);
  CHECK(made->resets == 1);
  CHECK(made->last == reset_kind::power_on);
  f.target->reset(reset_kind::software);
  CHECK(made->resets == 2);
  CHECK(made->last == reset_kind::software);
  CHECK(f.target->peripheral("HIDDEN").description().size == 0);
}

TEST_CASE("two machines of one process each build their own hidden model")
{
  hidden* first_model  = nullptr;
  hidden* second_model = nullptr;
  fixture first{m33(), "calls", options_with(first_model)};
  fixture second{m33(), "calls", options_with(second_model)};
  REQUIRE(first_model != nullptr);
  REQUIRE(second_model != nullptr);
  CHECK(first_model != second_model);
  first_model->value = 7;
  CHECK(second_model->value == 0);
}

TEST_CASE("a hidden model keeps an event port, its event fires at its time")
{
  hidden* made = nullptr;
  fixture f{m33(), "calls", options_with(made)};
  made->arm(42, 1'000'000);
  f.run_to_stop({.max_instructions = icount{1'000'000}, .until_time = popcorn::vtime{5'000'000}});
  REQUIRE(made->fired.size() == 1);
  CHECK(made->fired.front() == 42);
}

TEST_CASE("a snapshot saves and restores the hidden model state and a pending event")
{
  hidden* made = nullptr;
  fixture f{m33(), "calls", options_with(made)};
  made->value = 9;
  made->arm(5, 3'000'000);
  auto const bytes = core::encode_snapshot(f.target->snapshot().data());

  hidden* other_model = nullptr;
  fixture other{m33(), "calls", options_with(other_model)};
  other_model->value = 1;
  other.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  CHECK(other_model->value == 9);
  CHECK(other_model->loads == 1);
  other.run_to_stop(
      {.max_instructions = icount{1'000'000}, .until_time = popcorn::vtime{4'000'000}});
  REQUIRE(other_model->fired.size() == 1);
  CHECK(other_model->fired.front() == 5);
}

TEST_CASE("a snapshot restores only into a machine with the same hidden models")
{
  hidden*    made = nullptr;
  fixture    f{m33(), "calls", options_with(made)};
  auto const bytes = core::encode_snapshot(f.target->snapshot().data());
  fixture    plain{m33(), "calls", core::machine_options{}};
  CHECK_THROWS_AS(
      plain.target->restore(core::snapshot{core::decode_snapshot(bytes)}), popcorn::config_error);
}

TEST_CASE("a hidden model named like a description peripheral is refused")
{
  core::machine_options options;
  auto const            name = m33().peripherals.front().name;
  options.hidden_models.emplace(
      name,
      [](periph::model_context& ctx, popcorn::peripheral_desc const&)
          -> std::shared_ptr<periph::model> { return std::make_shared<hidden>(ctx); });
  CHECK_THROWS_AS((fixture{m33(), "calls", std::move(options)}), popcorn::config_error);
}

TEST_CASE("memory and register access, a spin and a trace record run beside a hidden model")
{
  hidden*    made = nullptr;
  fixture    f{m33(), "calls", options_with(made)};
  auto const result = f.run({.max_instructions = icount{200'000}});
  CHECK((not result.stopped or result.stopped->reason != stop_reason::fault));
}
