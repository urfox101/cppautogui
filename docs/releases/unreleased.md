# cppautogui (unreleased)

Changes on `main` after v0.5.0. Move them into the next version's notes when it is released.

## Fixed

- **Stop chord releases held input at once:** Ctrl+Alt+F12 now releases keys and buttons held with `key_down`/`mouse_down` (and any button the server still has pressed) about 25 ms after the chord trips. No further tool call is needed, and a read-only call that is still running, such as `wait_change`, `ui_wait` or `window_wait`, does not delay it. A background thread per MCP connection watches the stop latch. It shares only the held-input ledger and each input operation's lock with the tool calls. The release on the next call after the stop chord stays as a backstop. This removes the v0.5.0 known limitation.
