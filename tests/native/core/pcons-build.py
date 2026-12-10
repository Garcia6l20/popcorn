from pathlib import Path

from pcons import context

from popcorn_build.config import project_dir
from popcorn_build.firmware import firmware
from popcorn_build.testing import add_doctest, alias_bare_name, depend_on_generated, m33_variants

project = context.current_project
here = Path(__file__).resolve().parent
core = project.get_target("popcorn_core")
core_static = project.get_target("popcorn_core_static")
smoke_support = project.get_target("popcorn-test-smoke")
test_support = project.get_target("popcorn-test-support")
test_support_static = project.get_target("popcorn-test-support-static")
toy = str(project_dir / "tests" / "data" / "desc" / "toy.json")
core_data = project_dir / "tests" / "data" / "core"

add_doctest("core-types", [here / "test_types.cpp"], [core])
add_doctest("core-fwd", [here / "test_fwd.cpp"], [core])
add_doctest("core-time", [here / "test_time_types.cpp", here / "test_clock.cpp"], [core])
add_doctest("core-services", [here / "test_services.cpp"], [core])
add_doctest("core-errors", [here / "test_errors.cpp"], [core])
add_doctest(
    "core-description",
    [here / "test_description.cpp"],
    [core],
    env={
        "POPCORN_TOY_DESC": toy,
        "POPCORN_DESC_SCHEMA": str(
            project_dir / "data" / "schema" / "part_description.schema.json"
        ),
    },
)
bench_description = project.Program(
    "bench-description", project.default_environment, sources=[here / "bench_description.cpp"]
)
bench_description.link(core)
alias_bare_name(bench_description)
add_doctest(
    "core-machine-api",
    [here / "test_machine_api.cpp", here / "test_trace.cpp", here / "test_snapshot.cpp"],
    [test_support, core],
    env={"POPCORN_TOY_DESC": toy},
)
add_doctest("core-unicorn-dev", [here / "test_unicorn_dev.cpp"], [smoke_support, core])

smoke_elf, smoke_firmware = firmware("smoke", "smoke")
test_smoke_fw = add_doctest(
    "core-smoke-fw",
    [here / "test_smoke_fw.cpp"],
    [smoke_support, core],
    env={"POPCORN_SMOKE_ELF": str(smoke_elf)},
)
if smoke_firmware is not None:
    test_smoke_fw.depends(smoke_firmware)

core_firmware = {
    name: firmware("core", name)
    for name in (
        "basic",
        "run",
        "alu",
        "idle",
        "calls",
        "periph",
        "mmio",
        "intercepts",
        "snapshot",
        "branches",
        "spin",
        "fnv",
        "irq",
    )
}
m33_env = {
    "POPCORN_M33_DESC": str(core_data / "m33.json"),
    "POPCORN_M33_CODE_ALIAS_DESC": str(m33_variants()["m33_code_alias"]),
    **{f"POPCORN_FW_{name.upper()}": str(elf) for name, (elf, _) in core_firmware.items()},
}
basic_firmware = core_firmware["basic"][1]
add_doctest("core-memory-map", [here / "test_memory_map.cpp"], [test_support, core], env=m33_env)
test_machine_load = add_doctest(
    "core-machine-load", [here / "test_machine_load.cpp"], [test_support, core], env=m33_env
)
if basic_firmware is not None:
    test_machine_load.depends(basic_firmware)

test_run_loop = add_doctest(
    "core-run-loop",
    [
        here / "test_run_loop.cpp",
        here / "test_precise_exit.cpp",
        here / "test_budget_mode.cpp",
        here / "test_it_step.cpp",
        here / "test_until_entry.cpp",
    ],
    [test_support_static, core_static],
    env=m33_env,
)
test_events = add_doctest(
    "core-events", [here / "test_events_idle.cpp"], [test_support_static, core_static], env=m33_env
)
test_calls = add_doctest("core-calls", [here / "test_calls.cpp"], [test_support, core], env=m33_env)
add_doctest("core-bus", [here / "test_bus.cpp"], [core_static])
test_intercepts = add_doctest(
    "core-intercepts", [here / "test_intercepts.cpp"], [test_support, core], env=m33_env
)
test_watches = add_doctest(
    "core-watches",
    [here / "test_watches.cpp", here / "test_engine_entry.cpp"],
    [test_support, core],
    env={**m33_env, "POPCORN_NATIVE_SRC": str(project_dir / "native" / "src")},
)
test_memory_grant = add_doctest(
    "core-memory-grant", [here / "test_memory_grant.cpp"], [test_support, core], env=m33_env
)
test_bit_band = add_doctest(
    "core-bit-band", [here / "test_bit_band.cpp"], [test_support, core], env=m33_env
)
bench_run_loop = project.Program(
    "bench-run-loop", project.default_environment, sources=[here / "bench_run_loop.cpp"]
)
bench_run_loop.link(test_support)
bench_run_loop.link(core)
bench_run_loop.private.defines.extend(
    f'{variable}="{value}"' for variable, value in m33_env.items()
)
alias_bare_name(bench_run_loop)
depend_on_generated(bench_run_loop, m33_env.values())
for _, target in core_firmware.values():
    if target is not None:
        test_run_loop.depends(target)
        test_events.depends(target)
        test_calls.depends(target)
        test_intercepts.depends(target)
        test_watches.depends(target)
        test_memory_grant.depends(target)
        bench_run_loop.depends(target)

bench_mmio = project.Program(
    "bench-mmio", project.default_environment, sources=[here / "bench_mmio.cpp"]
)
bench_mmio.link(test_support_static)
bench_mmio.link(core_static)
bench_mmio.private.defines.extend(f'{variable}="{value}"' for variable, value in m33_env.items())
alias_bare_name(bench_mmio)
depend_on_generated(bench_mmio, m33_env.values())
for _, target in core_firmware.values():
    if target is not None:
        bench_mmio.depends(target)

test_machine_snapshot = add_doctest(
    "core-machine-snapshot",
    [here / "test_machine_snapshot.cpp"],
    [test_support, core],
    env=m33_env,
)
bench_snapshot = project.Program(
    "bench-snapshot", project.default_environment, sources=[here / "bench_snapshot.cpp"]
)
bench_snapshot.link(test_support)
bench_snapshot.link(core)
bench_snapshot.private.defines.extend(
    f'{variable}="{value}"' for variable, value in m33_env.items()
)
alias_bare_name(bench_snapshot)
depend_on_generated(bench_snapshot, m33_env.values())
for _, target in core_firmware.values():
    if target is not None:
        test_machine_snapshot.depends(target)
        bench_snapshot.depends(target)

test_trace_feed = add_doctest(
    "core-trace-feed", [here / "test_trace_feed.cpp"], [test_support, core], env=m33_env
)
for _, target in core_firmware.values():
    if target is not None:
        test_trace_feed.depends(target)

test_coverage = add_doctest(
    "core-coverage", [here / "test_coverage.cpp"], [test_support_static, core_static], env=m33_env
)
for _, target in core_firmware.values():
    if target is not None:
        test_coverage.depends(target)

test_clock_gate = add_doctest(
    "core-clock-gate",
    [here / "test_clock_gate.cpp"],
    [test_support_static, core_static],
    env=m33_env,
)
for _, target in core_firmware.values():
    if target is not None:
        test_clock_gate.depends(target)

test_claimed_write_once = add_doctest(
    "core-claimed-write-once",
    [here / "test_claimed_write_once.cpp"],
    [test_support_static, core_static],
    env=m33_env,
)
for _, target in core_firmware.values():
    if target is not None:
        test_claimed_write_once.depends(target)

test_spin = add_doctest(
    "core-spin", [here / "test_spin.cpp"], [test_support_static, core_static], env=m33_env
)
for _, target in core_firmware.values():
    if target is not None:
        test_spin.depends(target)

test_host = add_doctest("core-host", [here / "test_host.cpp"], [test_support, core], env=m33_env)
for _, target in core_firmware.values():
    if target is not None:
        test_host.depends(target)

test_shared_tls = add_doctest(
    "core-shared-tls", [here / "test_shared_tls.cpp"], [test_support, core], env=m33_env
)
for _, target in core_firmware.values():
    if target is not None:
        test_shared_tls.depends(target)

test_host_concurrent = add_doctest(
    "core-host-concurrent",
    [here / "test_host_concurrent.cpp"],
    [test_support, core],
    env=m33_env,
)
for _, target in core_firmware.values():
    if target is not None:
        test_host_concurrent.depends(target)

add_doctest("core-window-barrier", [here / "test_window_barrier.cpp"], [core])
test_system = add_doctest(
    "core-system",
    [here / "test_system.cpp"],
    [test_support, core],
    env=m33_env,
)
for _, target in core_firmware.values():
    if target is not None:
        test_system.depends(target)
bench_window_barrier = project.Program(
    "bench-window-barrier",
    project.default_environment,
    sources=[here / "bench_window_barrier.cpp"],
)
bench_window_barrier.link(test_support)
bench_window_barrier.link(core)
bench_window_barrier.private.defines.extend(
    f'{variable}="{value}"' for variable, value in m33_env.items()
)
alias_bare_name(bench_window_barrier)
depend_on_generated(bench_window_barrier, m33_env.values())
for _, target in core_firmware.values():
    if target is not None:
        bench_window_barrier.depends(target)

test_loop_waker = add_doctest(
    "core-loop-waker",
    [here / "test_loop_waker.cpp"],
    [test_support_static, core_static],
)
test_loop_waker.private.include_dirs.append(project_dir / "native" / "src" / "core")

test_log_queue = add_doctest(
    "core-log-queue",
    [here / "test_log_queue.cpp"],
    [test_support_static, core_static],
)
test_log_queue.private.include_dirs.append(project_dir / "native" / "src" / "core")

test_facade_support = add_doctest(
    "core-facade-support", [here / "test_facade_support.cpp"], [test_support, core], env=m33_env
)
for _, target in core_firmware.values():
    if target is not None:
        test_facade_support.depends(target)

test_device_window = add_doctest(
    "core-device-window",
    [here / "test_device_window.cpp"],
    [test_support_static, core_static],
    env=m33_env,
)
for _, target in core_firmware.values():
    if target is not None:
        test_device_window.depends(target)

test_device_window_contract = add_doctest(
    "core-device-window-contract",
    [here / "test_device_window_contract.cpp"],
    [test_support_static, core_static],
    env=m33_env,
)

test_page_hooks = add_doctest(
    "core-page-hooks",
    [here / "test_page_hooks.cpp"],
    [test_support_static, core_static],
    env={**m33_env, "POPCORN_NATIVE_SRC": str(project_dir / "native" / "src")},
)
for _, target in core_firmware.values():
    if target is not None:
        test_page_hooks.depends(target)

test_hidden_models = add_doctest(
    "core-hidden-models", [here / "test_hidden_models.cpp"], [test_support, core], env=m33_env
)
for _, target in core_firmware.values():
    if target is not None:
        test_hidden_models.depends(target)

test_power_cycle = add_doctest(
    "core-power-cycle", [here / "test_power_cycle.cpp"], [test_support, core], env=m33_env
)
for _, target in core_firmware.values():
    if target is not None:
        test_power_cycle.depends(target)

test_host_pty = add_doctest(
    "core-host-pty",
    [
        here / "test_host_pty.cpp",
        project_dir / "native" / "src" / "bind" / "pty.cpp",
    ],
    [test_support_static, project.get_target("popcorn_usb_static"), core_static],
    env=m33_env,
)
test_host_pty.private.include_dirs.append(project_dir / "native" / "src" / "bind")
for _, target in core_firmware.values():
    if target is not None:
        test_host_pty.depends(target)
