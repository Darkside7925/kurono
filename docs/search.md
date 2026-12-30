# Universal search

One search for the whole system. Press **Super+Space** (or click the magnifier in the menu bar) and type.

## What it finds

| Group | What | Enter does |
| --- | --- | --- |
| Answer | a calculator (`2*(3+4)^2`, `15% of 80`) and unit conversions (`5 km in mi`, `70 F in C`) | copies the answer |
| Command | anything that starts with `>` (`>ls -la`) | runs it in a new terminal |
| Apps | everything the dock and start menu launch, installed packages, Firefox | starts the app |
| Settings | every Settings page by name and keyword ("wifi" finds Network, "dark" finds Personalize), and its main switches | opens that page |
| Files | file names under `/home/user` | opens the file in its app (folders open in Files) |

With an empty box the panel lists the things you opened from it last (recent searches).

## Keys

- Up / Down: move through the results. Page Up / Page Down: five at a time.
- Tab / Shift+Tab: jump to the next / previous group.
- Enter: open. Ctrl+Enter on a file: show its folder.
- Backspace: delete a letter. Ctrl+Backspace or Ctrl+U: clear the box.
- Esc, Super+Space, or a click outside the panel: close.
- The mouse works too: hover to select, click to open, wheel to scroll.

Ranking: names that start with what you typed first, then word starts, then fuzzy matches. Things you open often and recently rank higher.

## Settings > Search

- **Search files**: file names are indexed by a background worker. Turn it off to leave files out.
- **Excluded folders**: folder names, separated by commas, skipped at any depth (default `.cache,.git,node_modules,vmshare`).
- **Index**: whether it is ready, how many files it holds, how much memory it uses.
- **Clear recent searches**.

ui.conf keys: `search.index_files`, `search.exclude`, `search.max_files`.

## For developers

- Engine: `src/system/search_index.*` (apps, settings, files, calculator, recents, worker). `SearchIndex::Query` is thread safe and cheap enough to call on every key.
- Panel: `src/ui/search_panel.*`. The input thread only queues key edges (`SearchPanel::KeyEvent`); the desktop frame (`SearchPanel::Pump`) runs the query and launches the choice, so no window is created from the input thread.
- Settings page: `src/apps/settings_mod_search.cpp`, built into the kernel and into the ring-3 Settings app. The numbers come from `SearchStats` (kernel: the index; ring 3: the `search.*` info keys of the settings service).
- Pages and switches register their keywords once at boot (`SystemSettings::RestoreAtBoot`).
- Boot test: `kurono.searchtest=1` prints `[searchtest] PASS`. `kurono.searchtest=seed` creates demo files and recents. `kurono.search=0` turns the engine off.
