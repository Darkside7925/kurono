# Workspaces

Workspaces are separate desktops for your windows. Put the browser on one, your
editor on another, and flip between them without closing anything. Windows open
on the workspace you are on, and a window lives on one workspace at a time.
Settings > Multitasking sets how many there are (1 to 9, four by default).

## Switching

| Keys | What it does |
| --- | --- |
| Super+Ctrl+Right / Left | Go to the next or previous workspace. The desktop slides; the menu bar and dock stay put. |
| Super+Ctrl+Shift+Right / Left | Take the focused window along. |
| Super+Tab | Open the overview (see below). |

You can also click a dot in the menu bar (a number box in the classic taskbar):
the filled dot is the workspace you are on, a brighter small dot has windows
on it, a dim one is empty.

Opening a window that lives on another workspace takes you there first. That
covers a dock or taskbar click, a notification, Alt+Tab, and an app asking for
focus.

## The overview

Super+Tab shows every workspace as a card with its windows in miniature.

- Click a card to go to that workspace.
- Click a window to go there and focus that window.
- Drag a window onto another card to move it. You stay where you are.
- Left and Right (or Tab and Shift+Tab) pick a card, Enter goes there, 1 to 9
  jump straight to a workspace. Esc, or a click on empty space, closes it.

A small dot on a window means it is shown on every workspace.

## One window on every workspace

Right-click a window's title bar and choose **Show on all workspaces**. The
window then appears on each workspace (a music player, a chat). Choose it again
to put the window back on the workspace you are on.

## The dock

A dock tile whose windows are all on other workspaces shows a ring under it
instead of a dot. Clicking it takes you to that workspace.

## Settings > Multitasking

- **Number of workspaces**: 1 to 9. Windows on a workspace that goes away move
  to the last one that is left.
- **Animate switching**: the slide between workspaces. Off, it changes at once.
- **Alt+Tab lists**: only the windows of this workspace, or all of them.

## Boot flags

| Flag | Effect |
| --- | --- |
| `kurono.ws.anim=0` | switch at once, no slide |
| `kurono.wstest=1` | self test, prints `[wstest] PASS` or `FAIL why` |
| `kurono.wstest=seed` | spreads windows over several workspaces (screenshots) |
| `kurono.wstest=overview` | seed, then opens the overview |
