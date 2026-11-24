# Device windows

A device window is a guest address range backed by host memory that a peripheral model declares
while the machine builds its models. Code runs from it at engine speed, the model opens and closes
it at run time, routes its stores and watches its loads. The API is `popcorn/core/window.hpp`
(`core::device_window`, `core::window_request`, `core::window_state`) and
`periph::model_context::declare_window`.

## Declaration and lifetime

- A model declares each window once, from its factory or constructor:
  `ctx.declare_window({.name = "OCTO1", .start = 0x9000'0000, .size = 64 << 20, ...})`. A call
  after the machine attached its models throws `model_error`. The window lives as long as the
  machine.
- The name is unique among windows, description regions and peripherals. Start and size are
  multiples of the engine page. A window overlapping a description region, a peripheral window,
  the scratch region, a `raz_wi` range or another window is a `config_error` keyed
  `windows[<name>]`, as is a window declared by a model whose `stateless()` is true.
- `fill` 0 buffers are committed lazily, so untouched pages cost no resident memory. Any other
  fill is written at declaration.
- The window's controller is the declaring model. A window starts closed.
- `model_context::windows()` lists every declared window (`core::window_info`: name, range,
  `secure` as declared, controller name, store mode), complete once every factory ran.

## Gate

`set_state(window_state)` takes a mode, access bits and an extent:

| mode | CPU, DMA, filtered debugger, `m.mem(secure)` | unfiltered debugger, `m.mem` |
|---|---|---|
| `closed` | fails as an unmapped access | stored bytes |
| `open` | loads and fetches at engine speed, stores by `store` and `write` | stored bytes |
| `floating` | reads 0, stores dropped, one `model_warning`, `model_error` under `strict_peripherals` | stored bytes |

- The extent is the reachable part of an open window, in engine pages. The rest behaves closed.
- A change from a model callback applies at once, except while the engine runs with the guest pc
  inside the window: it then applies at the next translated block. The rest of the block of the
  call sees the old state.
- `store`: `direct` writes the bytes, `routed` calls the model's `on_memory_write`, `fault` and an
  open window without `write` refuse the store, a BusFault for the CPU and a transfer error for DMA.
  The bus firewall judges the store first, see "Order of the checks".

## Loads

- `wrote(offset, size)` tells the machine the owner changed the bytes and retires translated code
  over them.
- `watch_loads(offset, size, on)` reports each CPU, DMA and filtered debugger load of the range to
  the owner's `on_memory_read`, before the load reads its bytes. Every load starting on a watched
  engine page takes the engine's slow path.
- A window declared with `data_view` takes `set_load_view(offset, size, view)`: `zero` loads read
  0, `notify` loads return the owner's `on_window_load` value. Fetches keep the stored bytes. The
  machine installs the engine bus filter, so host bulk accesses go one access at a time.

## Order of the checks

For a CPU, DMA or filtered debugger data access the machine asks, in order:

1. The window gate: a closed window, an access outside the extent or a load of a window open
   without `read` fails as unmapped, and a floating window reads 0 and drops the store. The bus
   firewall never sees these accesses.
2. The bus firewall, `periph::bus_firewall::check_memory`. A store it refuses or drops never
   reaches the owner.
3. For a load the firewall allows, the data view. For a store it allows, the store mode and
   `write`: `direct` writes the bytes, `routed` calls the owner's `on_memory_write`, `fault` and
   `write` clear refuse the store.

The engine and the host paths follow the same order, also for a CPU store to a window the engine
maps without write, which reaches the core through the engine's protection fault. The firewall
comes before the view as MPCWM1 comes before OTFDEC in RM0481 Figure 1.

For an instruction fetch, a closed or out-of-extent page faults with no firewall call. An open page
is judged by the firewall's `memory_page` when the engine maps it, so a fetch the firewall refuses
is a BusFault, with the firewall's event, before the window's `fetch` bit is tested.

## TrustZone

The STM32 TZSC firewall (`gtzc.cpp`) reads `windows()` when it resolves its memory map. A window
whose name starts with the region prefix of a watermark controller the model serves gets that
controller's verdicts, its sub-region offsets counted from the window's start, as a description
region of that prefix does. The TZSC serves MPCWM4, prefix `BKPSRAM`. A window under another name
gets no memory verdict. The window adds no firewall: a TrustZone machine keeps one bus firewall.

## Snapshot, reset and power cycle

- A snapshot saves a window not declared `derived` as the engine pages that differ from its fill,
  by name. A restore refuses a snapshot whose window name or size differs from the machine's.
- A restore closes every window and sets every view to `normal` before the owner's `load()`,
  which reopens the window and refills a `derived` one. Watched ranges are kept.
- A reset of any kind keeps the bytes, the state, the views and the watched ranges. The owner's
  `reset()` sets them, also during an in-run reset under `reset_and_continue`.
- A power cycle sets every window neither `retain` nor `derived` to its fill.
