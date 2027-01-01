# ZeroCAT

ZeroCAT is a command runner for the Cardputer Zero Linux console. It lets you run saved EtherCAT and Linux diagnostic commands from a keyboard menu and keep their output as local logs.

## Build and run

On Debian, install a C++17 compiler and the `nlohmann-json3-dev` package. From the project directory, run:

```sh
mkdir -p build
g++ -std=c++17 -Wall -Wextra -Wpedantic src/main.cpp -o build/cardputer-command-runner
./build/cardputer-command-runner
```

## Command menu

The menu checks master 0 in the background with `ethercat master -m 0` every
three seconds. `EC IDLE`, `EC OP`, and `EC ORPHAN` show the IgH master phase.
`EC ?` means pending or unknown, `EC ERR` indicates a failed query, and
`EC N/A` indicates a missing tool. The probe requires GNU `timeout` and runs
with the current user's permissions.

The same master query supplies the slave count. `S:3` means master 0 reports
three slaves, `S:0` means it reports zero, and `S:?` means the count is
unavailable in the report. The count describes discovered devices across all
states.

The header displays the selected command's position and the list size. The
status line shows its timeout and category or the latest action result.
The header also shows the physical Ethernet carrier state for `eth0` as
`ETH UP`, `ETH DOWN`, or `ETH ?` when unavailable. It refreshes while
the main menu is open.
The header displays the device's local time in 24-hour format when there is
space. The clock updates automatically when the minute changes.
The header also shows the battery percentage from the Cardputer Zero's
BQ27220 fuel gauge when space permits. `--%` indicates unavailable data.

| Key | Action |
| --- | --- |
| **F / X** or **Up / Down** | Move through the list or scroll output |
| **1 / 0** | Jump to the first or last command in the main menu |
| **J** | Select the last command run in this session. Press Enter to run it again. |
| **Enter** | Run the selected command |
| **A / E** | Add a command or edit the selected one |
| **C** | Copy the selected command and its timeout to the end of the list and select the copy |
| **U / I** | Move the selected command up or down and save the new order |
| **B** | Search command text or categories regardless of ASCII letter case, then select a match |
| **G** | Assign a category to the selected command (up to 24 characters) |
| **D** | Delete the selected command after confirmation |
| **T** | Change the selected command's timeout in milliseconds |
| **L** | Open the log archive |
| **Q** | Quit from the main menu |
| **H** | Open the complete keyboard shortcut guide |

In an editor, **Backspace** removes the last character and **Ctrl+U** clears the field. **Enter** saves and **Esc** cancels. The command list must contain at least one entry.

The default timeout is five seconds. For a ten-second timeout, enter `10000`. While a command runs, the screen shows elapsed time, the remaining time until the timeout, and the most recent output as it arrives. **Esc** cancels a running command. When a timeout expires, ZeroCAT shows a message and returns to the list.

Commands run through `/bin/sh -c` with the current user's permissions. Shell quoting, pipes, and redirection work. Commands run without interactive keyboard input. EtherCAT commands such as `ethercat master` require a working IgH EtherCAT Master installation and access to `/dev/EtherCAT0`.

The command list is saved in `~/.config/cardputer-command-runner/commands.json`. Set `XDG_CONFIG_HOME` to an absolute path to use a different configuration directory.

## Save and browse logs

After a cancellation or timeout, press **S** in the main menu to save the
captured partial output before running another command. The log records the
reason for interruption and marks the exit code as unavailable.

Press **B** in a result or an open log to find text. **P** jumps to the previous
match and **N** jumps to the next. Both wrap around and highlight the selected match.

In the command search results, press **1** for the first match or **0** for
the last. **Enter** selects the command in the main menu and **Esc** cancels.
The search header shows the selected result's position, timeout in milliseconds,
and category. Long categories are clipped to the screen width.
Use **Z/C** or the left/right arrows to scroll the selected search result
horizontally. Selecting a different result resets the scroll position.

In command output and saved logs, use **F/X** for vertical scrolling and
**Z/C** (or the left/right arrow keys) for horizontal scrolling.
Press **U** or **I** to move up or down by one screen of output.
Press **1** to jump to the beginning or **0** to jump to the end of a command
result or an open log. Both keys keep the current horizontal position.
The output header shows the selected command, exit status, duration, and
visible line range. When a line extends beyond the screen, `C` followed by
a number indicates the first visible column.

Press **R** on a command result to run the same command again with its configured
timeout. This replaces the displayed result. Press **S** first to keep a copy.

Press **S** on the output screen to save the result. Each log includes the command, start, finish, and save times in UTC, status, exit code, duration, and combined standard output and standard error.

Logs are stored in `~/.local/share/cardputer-command-runner/logs/` by default. Set `XDG_DATA_HOME` to an absolute path to use a different data directory.

From the main menu, press **L** to see saved logs, newest first. Select a log with **F/X** and press **Enter** to read it. **Esc** goes back. To delete a log, press **D** in the archive and confirm with **Enter** or cancel with **Esc**.
Press **1** for the newest log or **0** for the oldest in the current list,
including filtered results.
Use **U/I** to move up or down by one page within the current archive list.

The archive header previews the selected log's command as you move through
the list. Logs without a readable command header still open normally.
The position counter shows the selected log and the total in the current
list. For example, `2/5` means the second of five matching logs.

Press **B** in the archive to filter logs by filename, command, or output. The
search ignores ASCII letter case and reads the first 32 KiB of each log. **Esc** clears
the filter and restores the full archive.

Press **O** in the archive to show only logs with a failed exit status. Press
**O** again to include all statuses while keeping your text search. **Esc**
clears both filters.
