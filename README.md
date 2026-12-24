<img src="assets/icon.svg" width="64" height="64" alt="">

# headlessmode

An agent skill for Hyprland: use the real desktop apps, with their real sign-ins and settings, on a hidden workspace.
Your focus, cursor and clipboard stay yours, hidden windows are silent, and a window can be handed over when it's your turn.

```
headless open zen "https://example.com"     # a hidden window of the browser you already run
headless see <win> --find search            # numbered elements, from accessibility
headless type <win> 42 "some text"
headless click <win> 57
headless show <win> --on 5                  # bring it to workspace 5, and you with it
```

Run `skill/headless` with no arguments for every command.

## Install

```
git clone https://github.com/Colon101/headlessmode
mkdir -p ~/.agents/skills ~/.claude/skills
ln -s "$PWD/headlessmode/skill" ~/.agents/skills/headless-mode
ln -s ~/.agents/skills/headless-mode ~/.claude/skills/headless-mode     # the same for ~/.codex/skills
```

Needs Hyprland with Lua config (tested on 0.57), PipeWire with WirePlumber, `grim` with `-T`, at-spi2-core,
python-gobject, `systemd --user`, `notify-send`, and `g++` with `pkg-config` and the Hyprland headers.

## How it works

- **Hiding:** a special workspace, plus a temporary window rule while an app opens. `render_unfocused` keeps it drawing.
- **Reading and pressing:** AT-SPI, the accessibility interface. Keys go to one window through a small
  Hyprland plugin, `skill/keys.cpp`, so your window keeps focus. It is built and loaded on first use, which reloads the Hyprland config.
- **Silence:** `skill/quiet.py` sets PipeWire's `softMute` on streams of hidden windows. It starts and ends by itself.

## Limits

- Apps started while accessibility was off expose no elements until they restart.
- Chromium and Electron text fields take English only.
- If your active window belongs to the same app as the hidden one, each key moves focus for an instant. Typing is safe,
  and keys wait while you have a menu open.
- Without `g++`, `pkg-config` and the Hyprland headers, keys fall back to `send_shortcut`, which can close an open menu.
- Games, canvases and drag-and-drop need a real mouse.
- An agent using this acts as you, in your signed-in apps. Only give it to agents you trust with that.

## License

[MIT](LICENSE)
