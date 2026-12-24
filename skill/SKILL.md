---
name: headless-mode
description: Use any app on the owner's desktop (Zen, Kitty, Files, Discord, any GUI) without showing it, with the owner's own profile, sign-ins and settings, then hand the window over when needed. Load automatically before clicking, typing in, reading or screenshotting a desktop app, before controlling the owner's own Zen, and whenever the owner says "headless", "headlessly", "in the background", "don't take over my screen" or "pop it out". Not for plain web scraping or testing a web page.
---

# Headless Mode

`~/.agents/skills/headless-mode/headless` runs real apps on a hidden Hyprland workspace. The owner's focus, cursor and
clipboard are left alone, and hidden windows are silent. Run it with no arguments for all commands.

## First: do you need a window at all?
- Data from a site, a video, a file: use an API, `curl`, `yt-dlp` or a CLI.
- Testing a page or a dev server: headless Chromium/Playwright.
- A signed-in site where you want page JavaScript, or a page with a human check: use the `browser-access` skill if it is installed.
- **A desktop app, or the owner's actual running browser: this skill.**

## The loop
```
H=~/.agents/skills/headless-mode/headless
$H open zen "https://example.com"  # prints the window id. A running app gives another window of itself
$H see 18000157 --find search     # numbered elements; leave out --find for all, add --shot x.png for a picture
$H type 18000157 42 "some text"   # then: $H key 18000157 Return
$H click 18000157 57
$H see 18000157                   # always look again: numbers go stale when the window changes
$H show 18000157 --on 5 --say "Pick a seat, then press Pay"     # hand it over and take the owner there
```
- `open kitty` gives the owner's own terminal: `see` prints its text, `type <win> "cmd"` then `key <win> Return`.
- Browser address bar: `key <win> CTRL+t`, `type <win> "https://…"` (or `"? words"` to search), `key <win> Return`.
- Pages load slowly: `see` again after a second rather than assuming a click failed.
- Web pages can be long. Prefer `--find`.
- Is a video playing? Take two pictures a few seconds apart. Its timer stops updating while the controls are hidden.
- Hidden windows are silent even though mixers list them as unmuted at 100%. Nothing to check or mute yourself.

## Rules
- Prefer `click` and `type <win> <n>` over `key`. Keys leave the owner's focus and menus alone, except when their active
  window belongs to the same app: focus then moves for an instant, and a key waits up to 20 s for an open menu to close.
- Open your own window. Don't work in a window the owner already had open unless the task is about that window.
- In the owner's browser, never close, reload or navigate tabs you did not open.
- `show` without `--on` never takes focus. Use `--on 5` or `--on empty` only when the owner has to act or asked for it.
- When you finish, `close` the windows you opened, unless you handed them over. Use the id `open` printed. Never pick
  windows by searching `list` for a word: titles contain anything, and that has closed the wrong app before.
- Sending, buying, deleting: the usual permission rules apply. Being hidden changes nothing.

## Limits
- "exposes no elements": the app was started while accessibility was off. Use `shot` and `key`, or restart it if it's yours.
- Chromium and Electron fields take English text only, and only while the owner's keyboard is on English.
- Games, canvases and drag-and-drop need a real mouse. `show` the window instead.
