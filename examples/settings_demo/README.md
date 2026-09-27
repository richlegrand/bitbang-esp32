# settings_demo

A device that exists to be configured. No camera and nothing to stream -- one
page with a Settings link on it, and the settings table is the point.

Flash this when working on the settings renderer or the settings wire format.
Every element of the vocabulary is declared at once, so a rendering defect
shows up next to the fifteen cases that render correctly, and there is no
video or sketch page to confuse it with a device problem.

## Build and flash

Wi-Fi credentials are not tracked. Copy the example and fill it in:

    cp sdkconfig.defaults.local.example sdkconfig.defaults.local
    $EDITOR sdkconfig.defaults.local

    idf.py build flash monitor

## Opening it

The device prints two URLs when it registers. The first lands on the one page,
which has a Settings link; the second goes straight there:

    I (7865) settings_demo:   URL:  https://test.bitba.ng/<uid>#<code>
    I (7865) settings_demo:   settings:  https://test.bitba.ng/<uid>#<code>/*settings

The fragment is `<code>[!flags]/<device-path>`, and a device path whose first
segment starts with `*` names a meta-page. `*console` and `*ota` work the same
way. Add `!debug` between the code and the `/` for bootstrap's console trace:
`#<code>!debug/*settings`.

## What is on each tab

Four tabs, because `group` is the tab label and a single group renders no tab
bar at all.

**Basics** -- the types that have a widget. A bool, an int with a range
rendered as a slider, an int with a range and a `step` that quantizes on write
(drag it to 1150 and the row comes back 1100), an int with **no** range at all,
and a string with a `maxlen` and its own rejection rules.

**Choices** -- an enum as a select, the same type as radios via
`render = "radio"`, and a preset whose setter writes three other settings --
two of them on another tab -- and calls `bitbang_settings_invalidate(NULL)` so
the page refetches. Nothing else on any device exercises invalidate.

**Guarded** -- the flags that change what a page may do. A `secret` whose value
never leaves the device (the declaration carries only whether one is set, and
export omits it entirely), a setting marked `reboot`, an action with a
`confirm` question, and an action that always refuses so the error path has a
row of its own.

**Readonly** -- values that report rather than configure, and deliberately
**no defaults**. The page offers "Restore defaults" only where there is
something to restore, so this is the tab that proves a button does not appear
where it would do nothing. It also carries a readonly bool, which is a case
that once rendered as the literal string `false`.

Nothing here reaches hardware. Every value is a plain variable and says so.
What is under test is the declaration, the widget, the write path and the
reply -- not what any of these would control.

## Why it is its own example

There is one settings page per device, and it renders every table that device
registered. A comprehensive table living inside a working sketch would put a
tab of inert controls on the same page as that device's real ones, with
nothing distinguishing them -- and `bitbang_camera` is what someone copies to
start their own project. This table used to live there.

It also replaces `settings-mock-server.py` in the server repo, a Python script
that stood in for a device and answered `/__bitbang/settings` by hand. That
was a second implementation of this protocol that nobody ever flashed, so it
drifted: by the end it declared settings the firmware had renamed and tabs it
no longer had. A declaration comes from a device. This is the device.
