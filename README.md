## Maintained by NovaDev404

<p align="center">
  <img src="https://raw.githubusercontent.com/novadev404/bh-server-patches/main/scc.png" width="700">
</p>

A complete, automated setup for running a **The Blockheads dedicated server** with native patches and mods. It handles dependencies, server binary setup, patch compilation, and server management, making deployment straightforward even with limited Linux experience.

Use it to host private or public worlds, or experiment with native C-based patches and mods.

## Requirements

- **OS:** Ubuntu 22.04 recommended
- **Access:** Root or sudo privileges
- **Tools:** `curl` (for the installer)
- **RAM:** 2 GB minimum; 4 GB or more recommended, especially with mods
- **Disk:** At least 25 GB free

## Installation

### 1. Connect to your server (VPS only)

Connect over SSH, or skip this step if working locally:

```bash
ssh your_user@SERVER_IP_ADDRESS
```

### 2. Install curl

Check with `curl --version`. On Debian/Ubuntu, install it with:

```bash
sudo apt update
sudo apt install curl -y
```

### 3. Run the installer

```bash
curl -sSL https://raw.githubusercontent.com/NovaDev404/bh-server-mods/main/installer.sh | sudo bash
```

The installer automatically:

- Installs dependencies, including `clang`, `make`, `screen`, and standard libraries.
- Downloads the official Blockheads server binary and fixes library compatibility issues.
- Compiles C source files into `.so` shared libraries, which are dynamically loaded at runtime.
- Organises patches and mods into:

  ```
  patches/
  ├── critical/
  ├── optional/
  └── mods/
  ```

Critical patches are always loaded. In-game slash commands use the server's native `BHServer` command path. The former Chat Command Bridge is retired because it introduced a second dispatch for each player command. Optional mods can be selected individually at startup.

## Create and start a world

Create a world and follow the prompts:

```bash
./blockheads_server171 -n
```

Press `CTRL + C` when finished. List existing worlds with:

```bash
./blockheads_server171 -l
```

Start a world using the server manager:

```bash
./server_manager.sh start YourWorldID 12153
```

Replace `YourWorldID` with your world name. `12153` is the default port and can be changed.

During startup, choose whether to enable the **Rank Manager**:

- `y`: Enable password-based authentication and ranks.
- `n`: Run without external authentication (vanilla behaviour).

You can also enable or disable each available optional patch or mod. Critical security patches are always enabled.

### Connect in-game

Open The Blockheads and connect to your server's IP address on port `12153`, or the port you selected.

## Patches and mods

Patches are native C-based runtime modules stored in `patches/` and loaded as `.so` files.

### Critical patches (always enabled)

- **`emoji_fix`:** Repairs legacy uppercase `\\Uhhhh` Unicode escapes, including UTF-16 surrogate pairs such as `\\UD83D\\UDE42`, at chat, property-list, and JSON boundaries. It also replaces malformed UTF-8 with U+FFFD while preserving valid UTF-8, skin-tone modifiers, flags, variation selectors, and ZWJ emoji sequences.
- **`name_exploit`:** Blocks invalid or empty player names and known exploit strings.
- **Native player-command routing:** In-game slash commands are handled by the server's native `BHServer` command path. The former Chat Command Bridge has been retired because it manually dispatched commands a second time.

- **`compact_logging`:** Formats GNUstep `NSLog` output as `YYYY-MM-DD HH:MM:SS [PID] INFO  message`, removes redundant process labels and milliseconds, and retains distinct thread IDs. Recognised world-load and player-connect messages are rewritten into consistent key/value-style events. Other messages are preserved with heuristic `INFO`, `WARN`, or `ERROR` classification. The full date and time are always included.

The formatter preserves GNUstep output routing, passes unrecognised log prefixes through unchanged, and terminates each rewritten message with exactly one newline. It affects `NSLog` output, not direct `printf()` or `fprintf()` calls; patch-specific startup messages therefore retain their existing prefixes. Severity labels are coloured automatically on a terminal (`INFO` cyan, `WARN` yellow, `ERROR` red, `DEBUG` grey). Set `BH_LOG_COLOR=always` or `BH_LOG_COLOR=never` to override detection. The server manager enables colours in its live console while stripping ANSI codes from the saved log file.

These critical patches cannot be disabled.

### Emoji regression tests

The Unicode normaliser has standalone regression tests for surrogate pairs, BMP and supplementary-plane escapes, ZWJ sequences, variation selectors, literal backslashes, malformed UTF-8, and JSON escaping.

Run them from the repository root:

```bash
clang -std=c11 -Wall -Wextra -Werror -pedantic tests/emoji_fix_test.c -o /tmp/emoji_fix_test
/tmp/emoji_fix_test
```

### Optional mods (selected at startup)

| Module | Purpose |
| --- | --- |
| `ban_all_new_drops` | Prevents newly spawned items from dropping on the ground (anti-lag/anti-grief). |
| `chest_dupe_plus_any_item` | Modifies chest behaviour for specific duplication mechanics. |
| `fill_chest_with_any_id` | Admin tool for filling chests with specific item IDs. |
| `mob_spawner` | Adds custom mob-spawning mechanics. |
| `pause_server_world` | Allows the world state to be frozen. |
| `time` | Adds `/time HH:MM` to set the world's 24-hour clock. Moderators and admins can change it; anyone can use `/time` to view it. |
| `place_banned_blocks` | Allows admins to place normally restricted blocks. |
| `spawn_any_tree` | Adds custom tree-generation utilities. |
| `world_edit` | Adds `/setblock`, `/fill`, `/del`, and `/replace` using direct coordinates. Requires the Coordinates mod; skips unloaded tiles. |
| `coordinates` | Adds `/coords` to display your own active Blockhead's tile coordinates. Required by coordinate-based WorldEdit commands. |
| `teleportation` | Adds `/tp X Y`, `/tp PlayerName X Y` (mod/admin), `/tp PlayerName`, `/tp p1 p2` (mod/admin), `/tp spawn`, and `/tp coords`; every teleport is saved to `world_db` after a five-second warning and disconnect, so the player rejoins at the destination. |
| `give` | Adds `/give <item> [amount]`; supports numeric IDs and names resolved from the server's native item-name function, then drops the requested amount beside your active Blockhead. |
| `server_tp_test` | Standalone debugging mod: `/tp test` uses the server-native teleport method to move the command sender 10 tiles right and 5 tiles up, without disconnecting. Load this instead of `teleportation` while testing. |
| `freight_car_patch` / `portal_chest_patch` | Fixes or modifies item behaviour to prevent crashes or exploits. |
| `player_limit_patch` | Raises the server and ENet 32-player caps. Select a maximum of 1–127 players when starting the world; defaults to 127. |

Use `/time 1:00` or `/time 13:02` to set the in-game clock. The command accepts 24-hour times from `0:00` through `23:59`; `/time` displays the current world time. Changing the time requires moderator or admin permissions.

The `give` mod accepts `/give <item> [amount]`. The amount is optional (defaults to 1) and can be from 1 to 99. Item names are resolved using the server binary's own `NSStringFromItemType(ItemType)` function, which is a local static function rather than an exported symbol. For the supplied non-PIE `blockheads_server171` executable, the mod verifies the executable code range and function bytes before calling it, then scans item types 1–1105. If the binary does not match that inspected build, native name lookup is disabled and named `/give` requests are refused; there is no fallback name table. Names are case-insensitive and ignore spaces, hyphens, and underscores, so `/give red brick 5` works. Numeric IDs must be valid game item types (1–1105). Examples: `/give dirt`, `/give stone`, `/give 1048`, `/give dirt 5`, and `/give red brick 5`. Successful replies identify the recipient Blockhead by its in-game character name.

Give and WorldEdit feedback is sent privately to the command sender. Teleport feedback is sent to the command sender and the owners of the Blockhead being moved and the destination Blockhead, where applicable. These mod messages are also written to the server console; they are not broadcast to unrelated players.

The optional `player_limit_patch` targets the supplied `blockheads_server171` binary. It raises both the server-side 32-player check and ENet peer allocation, then sets the world maximum to your selected value (up to 127). It validates the expected machine-code signatures before changing them; other server builds may use different machine code and are not assumed compatible.

Use `/tp X Y` to teleport yourself to explicit tile coordinates. Moderators and admins can use `/tp PlayerName X Y` to send another player to coordinates. Both forms use the same five-second warning, disconnect, and persistent `world_db` update; the affected player must rejoin to arrive at the destination. The existing `/tp PlayerName`, `/tp p1 p2`, and `/tp spawn` forms remain available. When Coordinates and Teleportation are loaded, `/coords` prints and stores your latest location; `/tp coords` returns you to your own saved location, while `/tp PlayerName coords` (mod/admin) sends that player to theirs.

## Server management

Use `server_manager.sh` to control servers:

| Action | Command |
| --- | --- |
| Start a world | `./server_manager.sh start YourWorldID 12153` |
| Stop a server and its Rank Manager, freeing the port | `./server_manager.sh stop 12153` |
| Stop all running servers | `./server_manager.sh stop` |
| Check server and Rank Manager status | `./server_manager.sh status 12153` |

View the live console:

```bash
screen -r blockheads_server_12153
```

Detach without stopping the server using `CTRL + A`, then `D`.

## Security and ranks

When enabled at startup, `rank_manager.sh` runs in the background and provides:

- IP-based player verification
- Mandatory password registration
- Automatic kicks for unverified players
- Protection against identity spoofing

### In-game player commands

Run these in player chat:

| Action | Command |
| --- | --- |
| Register a password | `!psw YOUR_PASSWORD YOUR_PASSWORD` |
| Change a password | `!change_psw OLD_PASSWORD NEW_PASSWORD` |
| Verify after an IP change | `!ip_change YOUR_PASSWORD` |

### Where mod commands work

Native mod commands are handled by the server's `BHServer` command chain. They work in **in-game player chat** and in the server's interactive console (stdin). Prefix console commands with `/`, for example `/pause` or `/tree diamond`. The server's native console-input handler forwards slash commands to `handleCommand:issueClient:` with no issuing player, so the installed mod hooks receive them with console/owner authority.

## Troubleshooting

**Port already in use**

Stop the server with `./server_manager.sh stop PORT`, or choose another port (for example, `12154`).

**Permission denied**

```bash
chmod +x server_manager.sh rank_manager.sh installer.sh
```

**Mods not working or compilation errors**

- Install dependencies with `./server_manager.sh install-deps`.
- Check that `.so` files exist inside `patches/`.
- Review the compilation output during installer execution.

## Support

Join the [official Discord](https://discord.gg/9GfcnqUxx8) for updates and support.
