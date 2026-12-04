from pathlib import Path

here = Path(__file__).resolve().parent
sources = [
    here / name
    for name in (
        "version.cpp",
        "page_hooks.cpp",
        "errors.cpp",
        "description.cpp",
        "time.cpp",
        "services.cpp",
        "trace.cpp",
        "snapshot.cpp",
        "bus.cpp",
        "calls.cpp",
        "coverage.cpp",
        "engine.cpp",
        "firewall_chain.cpp",
        "hooks.cpp",
        "host.cpp",
        "intercepts.cpp",
        "link_guard.cpp",
        "machine.cpp",
        "memory_map.cpp",
        "mmio.cpp",
        "peripherals.cpp",
        "run_loop.cpp",
        "snapshots.cpp",
        "spin.cpp",
        "symbols.cpp",
        "system.cpp",
        "trace_feed.cpp",
        "views.cpp",
        "window.cpp",
        "window_barrier.cpp",
    )
]
