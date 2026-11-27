# Systems

A `core::system` runs several machines on one virtual clock and links them over UART, SPI and
I2C. The type is declared in `native/include/popcorn/core/system.hpp`. The Python `System` wraps
it.

## Members and hosts

Each member is a machine served by its own host, which owns a native thread, see
[Threads](threads.md). The system links the hosts of its members with `member_link` wires. A
wire is one direction of a link. It has a sender, a receiver and a latency `L` above zero.

## Media

Every medium is a set of `member_link` pairs, so the barrier, the mailbox and the resets treat
all media alike. The binding keeps one `detail::medium` per `links=` entry: `uart_medium`,
`spi_bus_medium` and `i2c_bus_medium`, the last two over `periph::stm32::spi_medium` and
`i2c_medium`. A medium owns its links, its proxies and its tap, and `System` hands out the tap
by any end of the medium.

- A UART link is one `uart_wire` per direction.
- An SPI bus is a pair of links per slave. `spi_forth`, the M->S link, carries the master's
  select, frame and deselect posts and `spi_back`, the S->M link, the slave's replies. The star
  has the master at its centre, so each slave links to the master only.
- An I2C bus is a pair of links per target, the same star with the controller at its centre.
  `i2c_forth` carries the controller's address, write, read and STOP posts and `i2c_back` the
  target's answers. Each link's saved bytes start with a kind tag, and a link refuses the bytes
  of another kind with `config_error`.

Each end is a proxy on the board-device interface of the peripheral model. On the master side the
proxy is a board device of the SPI or I2C model, on the slave side it drives the model as a board
master does, through the model's link port. A device is a port of the medium and never a member.

### Link ports

`spi_link_port` and `i2c_link_port` are the attach route of a proxy, as `uart_link_port` is for
a UART. They live in internal headers and `spi_u5h5.cpp` and `i2c.cpp` implement them.

- `attach_target` and `attach_controller` give a proxy the model's `core::clock`. A target is
  added after the board devices. `attach_controller` takes an instance with no board controller,
  no board target and no link target. `detach_target` and `detach_controller` take it back.
- `mute` and `unmute` stop a proxy posting while its member resets.
- A target proxy hears every address and answers through the target port's `complete`, on a lane
  of its link. The model reports each phase's answer or drop to the controller proxy through
  `answered` and `dropped`.

### Stamps and replies

- A proxy stamps a post with the time the SDK call carries or the phase end it computes.
- Posts made at a drain go on their link's lane.
- The reply per accepted unit rule: every SPI frame and every I2C address, write or read phase a
  link accepts gets exactly one reply. Select, deselect and STOP posts are ordered by their unit
  number. A reply a reset or a give-back cuts off gets the undriven reply at the time the model
  reports it: all ones for an SPI frame, NACK for an I2C address or written byte and `0xFF` for
  a read byte.
- A reply decided at the receiver depends on the stamp and `L`, never on `Q`: a frame or phase
  ending at `t` is delivered at `t + L`, whichever barrier hands it.

### SPI reply rule

The master's frame stalls until the slave's reply returns. A frame ending at `t` is clocked by the
slave over `[t + L, t + L + fp]` and the master completes it at `t + 2 L + fp`. The reply is the
word the slave shifted out for that frame. A select edge posted at its stamp applies at the slave
`L` later. TXC, EOT, RXP and the hardware SS release follow the completion.

### I2C reply rule

The controller holds SCL low across a phase. An address, written byte or read byte ending at `t`
is replayed at the target over `[t + L, t + L + p]` and the target answers at `t + L + p + s`.
The controller continues `L` after the last answer, with the answers of several targets joined as
the open-drain bus does: ACK by OR, read byte by AND, the longest stretch and the first error of a
board target in attachment order. A remote target's answer carries its acknowledge and byte. A
deferred answer reaches the model through `i2c_target_port::complete` or `complete_read` with the
ticket it was given, and the model refuses a second completion of one answer.
The hold of a phase is `2 L + p + s`, TIMEOUT sets when it reaches TIMEOUTA,
and a completion due at the TIMEOUT instant comes after it.

## Windows and the barrier

The members meet at a `window_barrier` every quantum `Q` of system time. `Q` is the smallest
latency of the system, and the barriers fall at the system times `k * Q` from the start.

```mermaid
sequenceDiagram
    participant S as sender member
    participant B as barrier
    participant R as receiver member
    S->>S: run window k, post frames to the mailbox
    S->>B: arrive
    R->>B: arrive
    B->>B: last arriver runs the completion
    B-->>R: release
    R->>R: drain the wires, senders in member order, then link order
    R->>R: run window k + 1
```

- A member whose core runs is held at each barrier with `slice_request::hold_from_until`, so
  every post reaches its receiver at its exact time whatever `Q`, the slicing or the thread
  timing.
- A sender appends a frame to the mailbox of its current window. After barrier `k` the
  receiver drains the mailbox of window `k` on its own thread. The sender writes that mailbox
  again only in window `k + 2`, which holds only while every member arrives at every barrier.
- A frame that ends at sender time `t` is delivered at `t + L`. An SPI frame or I2C phase is a
  post of the same kind, stamped at its end.
- `member_link::sender_reset` and `receiver_reset` tell a link that a member reset. A frame in
  flight at a sender reset is aborted, and a receiver reset drops the frames whose arrival is
  still on the line, so the dropped set depends on the reset time and `L` only.

The barrier is `window_barrier` in `native/src/core/window_barrier.cpp`. The last party to
arrive runs a completion, then bumps a generation counter and wakes the sleepers. Waiters sleep
on a futex until that wake.

## Cost of a window

Every window costs the same work whatever the links carry: each member ends its engine run at
the barrier, the early arrivers sleep on the futex and the last one wakes them, each member
drains its inbound wires, plans its next slice and starts its engine again. Measured with
`perf` on two members at 460800 baud, 16-CPU x86 host, the difference between `L` = 5 us and
`L` = 100 us over 1.9 M windows:

- 2.6 us of wall time and 3.7 us of CPU per window, one voluntary context switch per window per
  sleeping member.
- 1.25 us of user CPU: engine exit and entry with block lookup 380 ns, translated code of blocks
  cut at the barrier 177 ns, memory dispatch 155 ns, barrier, planning and drains 111 ns, host
  mutex 106 ns, run loop 98 ns, host turn 61 ns, trace 32 ns.
- The rest in the kernel: one FUTEX_WAIT and one FUTEX_WAKE per window and the wake-up.
- No Python per window.

The window count is 1 / `Q` per virtual second, so the cost grows as `Q` shrinks, see the table
in the guide's "Latency and wall time".

## Halted members

A member with no goal while another member runs one is halted. Its core is held. After a barrier
it moves to the system's decision when it has an event or a stamp due before the pending barrier,
and at every pause, so its clocks, peripherals and DMA follow system time where something happens
on it. With nothing due it stands where it was last moved. When its host holds a queued command
or a watched descriptor is ready, it runs once in that window a slice that executes nothing, so
its boundary pump and the turn's commands take the input, which first moves it to the last
completed barrier, see "Host input to a sleeping member". A halted member's time counts in its
instruction count but not in a goal's budget.

## Members asleep at a member stop

A member whose goal runs and whose core sleeps stops a slice where it fell asleep, so its position
at a pause depends on `Q`. When a pause delivers a member stop at `P`, every such member below `P`
runs on to `P` after the third completion fixed the outcome as that member stop, past the pause's
drain. Its slice runs with `execute` off and none of its goal's stop conditions: the clock, the
events and the peripherals advance to `P` as for a sleeping core, the core executes no instruction
and enters no exception, and its goal stops nothing before `P`. The core stays out of Debug state,
so SysTick, CYCCNT and the timers that stop in Debug state keep counting. The slice holds at `P`
with `hold_from_until`, `stop_quiescent` off. A pty byte or a command posted as host input that
reaches the member during the move lands at `P` plus its own delay, see "Host input to a sleeping
member". An event a raw boundary hook schedules on the way stays pending and is taken at `P` when
the system resumes. A stop or an error that a model event raises on the way is recorded at `P`, once
per member, and joins the system's entries before the pause completes, so resume, `withdraw` and
`reset` see it. A member asleep past `P` stays where it fell asleep. A sleeper runs on to `P` at
delivered member stops only.

An IDLE pause moves every member below its point the same way, with `execute` off and no goal stop
conditions. A pty byte or a command posted as host input that reaches a member during the move lands
at the IDLE point plus its own delay. An event a raw boundary hook schedules on the way is taken at
the IDLE point when the system resumes, and a stop or an error raised on the way is recorded at that
point. The IDLE decision stands: the members' quiet state fixed it before the move.

## Host input to a sleeping member

A member whose core sleeps keeps its clock where it fell asleep, so every position the system
compares stays independent of `Q`. Host input moves it first: `land_host_input` runs a slice
that executes nothing, to the earlier of the runner's `member_driver::input_floor()`, the next
event and the next stamp, and the input then lands at the member's clock plus its own delay.

- The floor is the last completed barrier while the member stands asleep in a window, `P` during
  a park, the IDLE point during an IDLE move, the lag target during a catch-up, and the last
  completed barrier for a halted member. A floor at or below the member's clock moves nothing: a
  member that executes stands at or past the last completed barrier. A member whose goal resolved
  or failed has none.
- At the end of a pause each member's runner computes a pause floor, the last completed barrier
  `pending - Q`, the start of the window the resume runs first, none for a member whose goal
  resolved or failed, and the host takes it as `host::set_pause_floor` when it parks the
  member, `member_driver::pause_floor()`, none once the system closed. A load sets it again from
  the loaded `pending`, which needs the members restored first. A goal or free run start, a
  finish and a close clear it, and a reset or a restore of the member voids it. A command posted
  as input to a paused member, and a pin, analog or entropy drive, an ECC error raise, an RNG
  clock fault or a UART queue send of the binding, move the member there first, executing
  nothing. A reset of a paused member lands it there first, so the reset is
  dated at the floor. A parked input body that lands at a stamp's time runs before that stamp,
  which runs at the resume. A lone machine has no floor.
- The pty pump calls `land_host_input` before it delivers bytes or session edges. The host calls
  it before a turn's unstamped commands when one of them is host input, `host::post` with
  `input`, so a read, a write or a body posted without a stamp runs at the floor. Installing or
  removing a hook is not input and moves no member.
- A landing takes the engine's mail bit before each of its slices and sets it again after, so a
  command posted meanwhile neither stops the landing short nor loses its wake-up. While the
  engine holds a stop, reset or slice-end request, the landing moves nothing and the next slice
  takes the request.
- The last completed barrier holds no stop, so at a member stop a moved member still parks to
  the stop's point, and a post the drain at a barrier hands it, due less than one sender
  instruction period before that barrier, is still ahead of its clock: the move stops at the
  next event.
- Input that lands after a member's quiescent stop, from the boundary pump after the slice, is
  due inside the window: `ran()` then takes the stop as not quiescent, and the member runs the
  input in that window.
- A stamp posted from another thread below the later of the member's clock and its floor fails
  with `past_stamp`, running or paused, as on a busy member. A stamp the engine owner posts,
  from a native boundary hook or a posted body, is checked against the clock only.
- A raw `host_hooks::boundary` hook that schedules an event schedules it at the member's clock.

## Pacing on wall time

`system::resume` takes an optional `pacing`. A paced resume makes system time follow the wall
clock, on a `wall_pacer` held by the system, with a slice `S` of `pacing::slice`, 10 ms by
default.

- The system's position is its last completed barrier, the same for every member. A member's
  own clock does not measure the system's progress: unpaced, or with a goal that is not open, it
  stands while its core sleeps quiescent.
- While every goal left is open, a paced resume never takes the idle pause and never sleeps:
  the barrier completion skips the idle entry, and the members keep opening windows under the
  gate. A sleeping member stops quiescent each window as unpaced, and host input reaching it
  lands at the last completed barrier, which follows the wall clock. Pacing then changes no
  emulated result. A quiet system costs one slice per member per window: for two members at
  `Q` = 20 us, about 0.38 s of CPU per wall second with one pty bridge attached and 0.31 s
  without, measured on a 16-core host at a load average of 4 to 8. With a goal that is not open,
  members with nothing due pause as `pause_reason::idle`, paced or not.
- A paced resume anchors the wall clock at the pending barrier. The next paced resume keeps the
  anchor, so wall time spent paused counts as lag, of which the first barrier completion keeps
  one slice. An unpaced resume or a `load` drops it.
- Each member gates every window before it runs it, quiescent or not: the window ending at
  barrier `B` runs only once the wall clock allows `B`. Otherwise the member sleeps in
  `host_state::pace_wait` until the wall clock allows `B` plus one slice, so it runs about
  `S / Q` windows in a row and then sleeps once. `before_sleep` is not called for that sleep.
- A member woken early, by a command, a stamp, a watched descriptor or a wake, gates again at
  once. When the window may run, it runs it and wakes the other members to gate too, so a pty
  byte is taken within one window. When it may not, the member sleeps until the wall clock
  allows `B`. A pause request wakes every member the same way and is taken at the next barrier
  the wall clock allows.
- Members read the clock one after the other, so the wall clock can reach `B` between two reads:
  one member sleeps while another runs the window and would wait in the barrier for up to `S`. A
  member that closes the gate marks the window, then reads the clock once more and runs the
  window if it now may. A member that runs a window another member closed wakes the others, so
  the sleeper gates again at once.
- The barrier completion drops the lag beyond one slice: it moves the anchor so the wall clock
  allows at most the completed barrier plus one slice. It reads the clock and never sleeps.
- No member is capped inside a window. With `Q` above `S` a window runs only once the wall
  clock passed its end, so system time lags the wall clock by at most `S + Q` plus the host
  time of one window, and a member passes the barrier by at most the block or idle step that
  crosses it.
- The anchor takes no mutex. `resume` sets it while every member is parked, and only the
  barrier completion writes it afterwards, while every other member blocks in the barrier, so
  the barrier orders that write before the reads of the next window.
- The clock is a `system` constructor argument, empty for `steady_clock::now`. Tests pass a fake
  clock there and the same one to every member host through `host_hooks::wall_now`.

## Locks

The system has one mutex. Only threads that are not host threads take it, and a thread holding
it takes at most one host mutex at a time. Host threads never take the system mutex.

## Determinism

The frames, SPI frames, I2C phases, their times and every member's state do not depend on `Q`,
on the slicing or on the thread timing. The barrier and the mailbox rules above give that
property, and the linked_uart example tests it at several quanta, slicings and CPU counts.
