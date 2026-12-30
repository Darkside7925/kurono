# Debug Mode: how to ask for a test on the real machine

Debug Mode is an app in Kurono (desktop icon, search, `kos app launch debugmode`). It shows the
tests that lie in the folder `DEBUG` of the KURONO partition (`E:\DEBUG` from Windows) or in
`/home/user/Debug`. The person at the machine presses Run, follows a small card in the corner, and
the result lands next to the tests as `R0001.TXT`, `R0002.TXT`, ...

A test is a text file `NAME.TXT` (at most 8 letters or digits, 16 KB). No rebuild is needed. Example:

    title  Drag Firefox over a video wallpaper

    group  Dragging
    why    We need to know if the new drawing holds 240 Hz on the real screen.
    watch  [drag]
    need   [drag]
    bad    KERNEL PANIC

    open   firefox
    do     Grab Firefox by its title bar and move it around in circles | 10s
    wait   12s
    rate   How smooth was that?
    ask    Did anything tear or flicker? | No, A little, Yes
    write  Anything else you noticed?

## The head

| word | meaning |
| --- | --- |
| `title` `by` `why` `group` | shown on the card. Say in `why` what you learn from it, in plain words |
| `time` | your estimate (`40s`, `2m`). Left out: added up from the steps |
| `watch TEXT` | keep each log line of the test that contains TEXT (up to 6) |
| `need TEXT` | the test fails when no log line contains TEXT (up to 6) |
| `bad TEXT` | the test fails when a log line contains TEXT (up to 6) |

With no `need` and no `bad` there is nothing to judge: the result says DONE and the answers count.

## The steps (up to 24, in order)

| word | what happens |
| --- | --- |
| `do TEXT \| 10s` | 3 s to get ready, then a countdown while the person does it, then it goes on by itself |
| `do TEXT` | the same without a clock: the person presses Done |
| `say TEXT` | information, goes on with Next |
| `wait 12s` | nothing to do. Use it when your log lines come late |
| `open NAME` | starts an app: terminal files calculator camera clock store editor settings taskmanager browser media firefox |
| `run COMMAND` | runs it in the Kurono shell and keeps the output. Commands that need approval ask the person first |
| `scene NAME \| 8s` | plays a scripted scene by itself: drag resize anim scroll-files scroll-term alt-tab maximize menu-hover many-windows client-video idle. Its `[fluid]` lines come with `watch [fluid]` |
| `ask TEXT \| A, B, C` | one of up to 5 answers (default Yes, No) |
| `rate TEXT` | 1 to 5 |
| `write TEXT` | one line of free text |

`#` starts a comment line. A file with a mistake is still listed, with the line number and the reason in red.

## The result file

    KURONO DEBUG RESULT 1
    test: DRAGFF.TXT
    ...
    build: 0123456789abcdef
    steps:
    - 2 at 2510 ms, do: Grab Firefox ...
      answer after 13002 ms: time over
    log:
      | [drag] #1 Firefox 9.8 s: ...
    verdict: PASS
    reason: ...
    seconds: 41
    end

A file without `end` was cut off. The full log of the boot is in KTEST.LOG as always, the lines of Debug Mode have `[dbg]`.

## Good tests

- One question per test, under a minute when possible. The test runs once, so log what you
  need in the kernel first.
- Write for somebody who does not know your code. Say exactly what to click or move.
- The card redraws once a second while the person works, so it hardly disturbs a measurement.
  `scene` does not need the person.
- Never ask for passwords or private text. `write` answers are saved as they are.
- From Windows: put the file into `E:\DEBUG`, or into `tools/debugmode/tests` to ship it with the
  next copy.
