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

The engine and the host paths follow the same order. The engine asks the firewall before its
write hooks and before the protection fault of a window it maps without write, for a store as for
a load, so a routed or unwritable window's store is judged first. An unaligned store reaches the
protection fault whole, before the engine judges its bytes: the machine then asks the firewall
once for the whole store, as the host paths do. The firewall comes before the view as MPCWM1
comes before OTFDEC in RM0481 Figure 1.

Watches and trace sinks see the same accesses on every path. An access the firewall refuses with
a bus error reaches neither. A read-zero access reaches both, with 0 for a load and the written
value for a store. A routed store reaches them once the owner's `on_memory_write` took it, and a
store the owner refuses reaches neither.

For an instruction fetch, a closed or out-of-extent page faults with no firewall call. An open page
is judged by the firewall's `memory_page` when the engine maps it, so a fetch the firewall refuses
is a BusFault, with the firewall's event, before the window's `fetch` bit is tested.

## TrustZone

The STM32 TZSC firewall (`gtzc.cpp`) reads `windows()` when it resolves its memory map. A window
whose name starts with the region prefix of a watermark controller the model serves gets that
controller's verdicts, its sub-region offsets counted from the window's start, as a description
region of that prefix does. The TZSC serves MPCWM4, prefix `BKPSRAM`. A window under another name
gets no memory verdict. The window adds no firewall. The firewalls models install, up to four,
compose in install order: the first verdict that is not `allow` wins, a page is filtered when any
firewall filters it, and a grant covers the intersection of their allowed extents.

## Snapshot, reset and power cycle

- A snapshot saves a window not declared `derived` as the engine pages that differ from its fill,
  by name. A restore refuses a snapshot whose window name or size differs from the machine's.
- A restore closes every window and sets every view to `normal` before the owner's `load()`,
  which reopens the window and refills a `derived` one. Watched ranges are kept.
- A reset of any kind keeps the bytes, the state, the views and the watched ranges. The owner's
  `reset()` sets them, also during an in-run reset under `reset_and_continue`.
- A power cycle sets every window neither `retain` nor `derived` to its fill.

## Worked consumers

`tests/native/core/window_consumers.hpp` holds three toy models written as a consumer writes one,
and program `core-device-window-contract` runs each through the contract. Each case title starts
with the toy and the subject it checks, such as "serial flash, gate" or "bank controller,
snapshot".

### Serial flash in memory-mapped mode

`serial_flash` declares a 4 MB window over a 1 MB device array. The window is `derived`, so the
snapshot leaves it out and the owner refills it, and `routed`, so the owner sees every store:

```cpp
window = &ctx.declare_window({
    .name       = "OCTO",
    .start      = 0x9000'0000,
    .size       = 4u << 20,
    .store      = core::window_store::routed,
    .executable = true,
    .derived    = true,
});
```

- A register write that starts memory-mapped mode refills the device range and opens the window
  with the device size as its extent, `.first = 0` and `.size = extent()`. An access past the
  extent faults, a smaller device gives a smaller extent.
- An abort is `set_state({})`. Stored by code running in the window, it faults that code at its
  next block.
- A refill writes `bytes()` and calls `wrote(offset, size)`, which retires the translated code
  over the range. Code that stores into the range it runs from executes the new bytes after the
  block boundary.
- `on_memory_write` programs the device array and refills the stored range. A later load reads
  the programmed bytes, not the stored value.
- `load()` decodes the registers and the array, then opens and refills the window as the register
  write did. A restore closed it before `load()`.

### Read filter

`xor_filter` stands for an OTFDEC-like filter registered with the flash. The flash refills through
it in calls 16-byte aligned that never cross a 4096-byte boundary, and maps each filter range to a
window mechanism:

| range kind | window bytes | mechanism |
|---|---|---|
| decrypted | plaintext | refill through the filter |
| key error | zeros | `watch_loads` over the range, KEIF counted in `on_memory_read` |
| execute-only | plaintext | `data_view` window, `set_load_view(..., load_view::notify)`, `on_window_load` returns 0 and counts XONEIF |

- A fetch from a key-error range runs the zeros and raises no flag. An unfiltered debugger read
  raises none.
- A fetch from an execute-only range runs the plaintext. A data load by the CPU, DMA or the
  filtered debugger reads 0 and raises one XONEIF.
- With ENC set, `on_memory_write` writes the ciphertext of a 32-bit store to a decrypted range
  into `bytes()` and calls `wrote`, leaving the device array alone. Loads read the ciphertext until
  the next refill of the range.
- A filter change refills only the range it covers. The flash refuses a second filter.

### Bank controller

`memory_banks` declares four 64 MB `direct` windows. Untouched banks cost no resident memory. One
nibble of its `CTRL` register per bank decides the state:

```cpp
if((nibble & mbken) == 0)
  windows[index]->set_state({});
else if((nibble & faccen) == 0)
  windows[index]->set_state({.mode = core::window_mode::floating});
else
  windows[index]->set_state({.mode = core::window_mode::open, .write = (nibble & wren) != 0});
```

- A closed bank faults the CPU and fails DMA as unmapped, and keeps its bytes for the next open.
  `WREN` clear refuses a CPU store as a BusFault and a DMA store as a transfer error.
- A floating bank reads 0 and drops stores for the CPU, DMA and the filtered debugger, with one
  `model_warning` naming the window, and `model_error` under `strict_peripherals`.
- A bank declared with a `fill` other than 0 is written at construction. A `retain` bank keeps its
  bytes over a power cycle, a plain one returns to its fill.
- A snapshot saves each bank as its changed pages. `load()` reasserts every gate from the restored
  `CTRL`.

### Firewall

`window_firewall` reads `model_context::windows()` at its first call: the list is complete only
once every factory ran. It refuses the fetches and data accesses of a window declared `secure`,
whatever the access's attributes, since the core test part has no TrustZone. The engine and the
host paths both ask it, and the unfiltered debugger reads the bytes.
