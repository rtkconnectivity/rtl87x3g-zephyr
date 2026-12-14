SD power management test
========================

Checks that the RTL87X3G SDHC driver drives the card power gpio and the pinctrl
state correctly in every combination of the four operations an application can
perform on the card:

  bus off    fs_unmount() + forced disk CTRL_DEINIT  -> SDHC_POWER_OFF
  bus on     fs_mount()                              -> SDHC_POWER_ON
  write file fs_write() + fs_read() + verify
  enter pm   let the platform enter DLPS

A card insertion mounts and a removal unmounts+deinits automatically, from the
SDHC detect callback. Nothing else mounts or unmounts.

The system can only enter DLPS while the test says so: the test registers a
check callback (power_check_cb_register) that returns the test's own flag, so
"enter pm" is a step the test controls rather than something that can happen
anywhere. Store/restore callbacks (power_stage_cb_register) print one line per
DLPS entry and exit.

Build with CONFIG_SDHC_RTL87X3G_PIN_LOG=y (on by default here) and compare the
"[sdhc] pwr gpio ..." / "[sdhc] pinctrl ..." lines against the expectations
below. The driver only prints on a *change*, so "no line" is itself an
expectation.

The driver's own check callback only holds DLPS off for the duration of a single
command; a suspend between two commands is safe. The detect callback here still
closes the test's flag before it mounts or unmounts - it can be entered while an
"enter pm" step has that flag open, and a DLPS cycle in the middle of a mount
would split the pinctrl trace this test reads. Items 10 and 11 cover this: a
"[sd_pm] >>> enter dlps" between "SD card inserted" and "hotplug: inserted"
means the callback's gate came too late.

The overlay defines default/sleep/bus-off only. There is no "interrupt" state:
that one re-purposes DAT1 as an SDIO interrupt line and has no meaning for an SD
card. Every bus on and every resume therefore also prints

  [sdhc] pinctrl <state> kept, no "interrupt" state on this board (...)

which is expected, not a failure.

  west build -p -b rtl87x3g_evb tests/drivers/disk/sd_pm

WARNING: destructive, the card is formatted. Requires an operator to plug and
unplug the card when the test asks.

Booting with an empty slot is allowed: the suite setup waits in pm for a card
and then powers it back down, so item 01 still starts from the never-powered
state it is there to check.


Test items
----------

01 test_01_pm_from_boot
   Enter pm straight from boot, nothing has ever powered the card.
   power_mode starts at SDHC_POWER_OFF, so neither pm_action branch runs.
   Expect: no pinctrl line, no pwr gpio line. Pins stay in the bus_off state
   init() applied, power gpio stays at the 0 init() configured.

02 test_02_bus_off_then_pm            (original case 1)
   bus off, then enter pm.
   A bus off from the boot state is a no-op in the driver: set_io() is guarded
   on power_mode changing and it is already OFF.
   Expect: no pwr gpio line and no pinctrl line for the bus off itself, then a
   DLPS cycle that is equally silent - a bus-off suspend must not apply sleep,
   and a bus-off resume must not apply default.
   This is the item that catches a driver powering the card up on a deinit.

03 test_03_bus_on_no_pm
   bus off -> bus on with no DLPS in between. Formats the card if it is blank.
   Expect: pwr gpio 0 -> 1, pinctrl bus_off -> default.

04 test_04_bus_on_then_pm             (original case 2, inverted)
   Enter pm with the bus on and idle.
   Expect: pinctrl default -> sleep on entry, sleep -> default on exit. No pwr
   gpio line: the card keeps its power across DLPS.

05 test_05_write_after_wake           (original case 4)
   Write + read back straight out of the previous DLPS cycle, no re-mount.
   Expect: no pinctrl or pwr gpio line. Fails if resume did not restore the
   controller or left the pins in sleep.

06 test_06_write_then_pm              (original case 3)
   Write + read back, then enter pm immediately after the transfer.
   Expect: same as 04. Differs from 04 in that the controller was just active.

07 test_07_pm_twice_bus_on
   Two DLPS cycles back to back in the same bus state, then a write.
   Expect: the second cycle produces exactly the same transitions as the
   first. Catches a resume that only restores the pins once.

08 test_08_pm_wait_removal            (original case 7)
   Enter pm with the bus on, operator pulls the card, the detect gpio wakes
   the system.
   Expect: default -> sleep on entry; on wake sleep -> default (resume runs
   before the callback), then the removal callback drives pwr gpio 1 -> 0 and
   pinctrl default -> bus_off. A second DLPS cycle follows, now with the card
   powered down, and that one must be silent: a suspend that still applies
   sleep here would be driving the lines of an unpowered card.

09 test_09_bus_on_no_card
   Mount and write with an empty slot; both must fail.
   Expect: no pwr gpio line and no pinctrl line - a failed bring-up must not
   leave the card powered. This is the case that catches a "deinit then
   silently re-init" power leak.

10 test_10_pm_wait_insertion          (original case 8)
   Enter pm with the bus off, operator inserts the card, the detect gpio wakes
   the system.
   Expect: no pinctrl line on entry or exit (bus is off), then the insertion
   callback drives pwr gpio 0 -> 1 and pinctrl bus_off -> default.

11 test_11_write_after_insertion      (original case 6)
   Write + read back on a card the insertion callback brought up, then enter
   pm. The explicit "bus on" of the original case is a no-op here, the
   callback already mounted.
   Expect: no pinctrl/pwr line for the bus on, then as in 04.

12 test_12_pull_during_write          (original case 5)
   A long write; the operator pulls the card in the middle of it.
   Expect: the write fails rather than hangs, and the removal callback still
   gets to drive pwr gpio 1 -> 0 and pinctrl -> bus_off. Then a DLPS cycle
   with no pinctrl line (bus off). The write fails on the bus before the
   debounced detect pin is even serviced, so the callback trails it by a few
   tens of milliseconds.

13 test_13_recover
   Re-insert if needed, write once, bus off. Leaves the board in a sane state
   instead of ending on a pulled card.


Mapping from the original eight cases
-------------------------------------
  case 1 -> 02        case 5 -> 12
  case 2 -> 04        case 6 -> 11
  case 3 -> 06        case 7 -> 08
  case 4 -> 05        case 8 -> 10

Four of the original cases overlapped and were merged:
  - case 3's "bus on" is a no-op, case 2 already turned the bus on, so case 3
    is really "wake -> write -> enter pm" (item 06).
  - case 4 is then the same thing without the trailing pm (item 05), so the
    two are kept as one write-after-wake and one write-then-pm.
  - case 6's "bus on" is a no-op, the insertion callback already mounted
    (item 11).
  - case 7's end state (no card, bus off) is exactly case 8's precondition, so
    8 follows 7 as one sequence (items 08 -> 10) rather than two independent
    cases.

Five cases were missing and have been added:
  - 01 enter pm before the card has ever been powered, i.e. before any
    set_io() ran at all - the pins must still be exactly where init() left
    them.
  - 03 bus off -> bus on with no DLPS in between: the pure runtime
    bus_off <-> default transition, never exercised by the original eight.
  - 07 two consecutive DLPS cycles in the same bus state: suspend/resume
    idempotency.
  - 09 bus on / write with the slot empty: must fail without powering up.
  - 13 recovery, so the run does not end with a pulled card.
