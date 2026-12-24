# serialrewind

A KernelSU module that rewinds bionic **property "generation" serials** back to
their clean cold-boot values after each KernelSU soft reboot, so the device
reads as a freshly booted one.

## Why

A KernelSU *emulated soft reboot* (`stop; start`) restarts the main-class
services (zygote, surfaceflinger) and re-sets `sys.boot_completed`. Each of
those writes bumps that property's bionic serial counter. Tools that read those
counters (`__system_property_serial`) can tell a soft-rebooted device from a
fresh cold boot by the raised counts, while core daemons like `statsd` /
`tombstoned` stay untouched. `serialrewind` resets the counters to the values a
genuine cold boot would show.

| property | clean count | acts when |
| --- | --- | --- |
| `init.svc.zygote` | 0 | count > 0 |
| `init.svc.surfaceflinger` | 0 | count > 0 |
| `sys.boot_completed` | 0 | count > 0 |
| `init.svc.statsd` | 0 | count > 0 |
| `init.svc.tombstoned` | 0 | count > 0 |
| `dev.bootcomplete` | 0 | count > 0 |

## How it works

It writes **only** the 4-byte serial field (the property *value* is left
unchanged) with an atomic compare-and-swap through a writable `MAP_SHARED` mapping
of the backing `/dev/__properties__` file — no `write()`/`msync`, so the file
mtime is not disturbed. Properties are found **by name** via bionic and their
backing file is resolved via `/proc/self/maps`, so no context path is
hardcoded. The serials live in volatile tmpfs — a reboot restores everything.

A boot-time watcher (`serialrewind --watch`, started from `service.sh`) blocks
on the `sys.boot_completed` serial via `__system_property_wait`. Each time that
property is set to `1`, it waits a second, rewinds all counters and updates the
module card. It is the last tracked property written after a boot, a soft reboot
or a framework crash, so one pass covers them all. The watcher also reacts when
`statsd`, `tombstoned` or `dev.bootcomplete` changes on its own after boot
(`dev.bootcomplete` is written at boot completion, separately from
`sys.boot_completed`). The watcher never rewinds while Android is
still booting: that could hide the change from a process waiting on the property.
KernelSU runs `service.sh` again during a soft reboot, so each one starts a fresh
watcher.

## Install

Flash `serialrewind.zip` from the Releases page in the KernelSU manager. (Actions
artifacts are wrapped in an extra zip: extract that first.)

It starts right away on KernelSU versions with hot install; older ones need a
reboot or soft reboot. The module card shows the last result; until Android has
finished booting it shows the normal module description.

## Uninstall or disable

Both take effect immediately: the watcher notices and exits, no reboot needed.
After an uninstall, KernelSU deletes the leftover module files on the next
reboot. If you undo an uninstall or re-enable the module, press Action to start
the watcher again (a reboot also works).

## Status card

| Status | Meaning |
| --- | --- |
| ✅ Active | All counters are at their cold-boot values |
| ⚠️ Pending boot completion | Action was pressed before Android finished booting; the final check runs afterwards |
| ❌ Failed: 1 of 6 | A counter could not be reset; the reason is shown |
| ⚠️ No supported properties | None of the tracked properties exist |
| ⚠️ Inactive: disabled | The module is disabled |
| ⚠️ Inactive: pending removal | The module is uninstalled; files are deleted on the next reboot |

```
✅ Active
zygote 0 · sf 0 · boot 0 · statsd 0 · tomb 0 · devbc 0
```

## Action button

Runs a check, prints a report and refreshes the card.

```
✅ init.svc.zygote: 0
✅ init.svc.surfaceflinger: 0
✅ sys.boot_completed: 1 -> 0
✅ init.svc.statsd: 0
✅ init.svc.tombstoned: 0
✅ dev.bootcomplete: 0

✅ Completed
```

## Build

CI (`.github/workflows/build.yml`) builds the arm64 binary with the Android NDK
and packages `serialrewind.zip`. To build locally:

```sh
mkdir -p module/bin

# with the Android NDK
aarch64-linux-android26-clang -O2 -Wl,-z,max-page-size=16384 \
  src/serialrewind.c -o module/bin/serialrewind

# or on-device in Termux
clang -O2 -Wl,-z,max-page-size=16384 src/serialrewind.c -o module/bin/serialrewind

# package the flashable zip
rm -f serialrewind.zip
(cd module && zip -r9 ../serialrewind.zip .)
```

## Release

Change `version=` in `module/module.prop` (e.g. `v0.0.2`) and push to `main`. CI
derives `versionCode` from it (`major*10000 + minor*100 + patch`), then creates
the matching tag and release. Pushes that keep an already tagged version are
only built.
