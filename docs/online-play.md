# Online play

ReRevved Online uses System Link through an online server that one player
runs. Everyone uses the same ReRevved release and an invite code from the
same host. This is not an Xbox Live connection. On Windows the host needs
nothing but the game.

## Host or join

1. Set up your [game content](getting-started.md) before hosting.
2. The host presses **F1 > Online > Host Game**. The game restarts,
   runs the online server itself and asks the router to open its UDP port.
   **Hosting Status** on the same page shows when friends can join, or why
   hosting failed. **Stop Hosting**, which replaces Host Game while hosting,
   or quitting ends it and removes the port.
3. Friends click Join on the host's Discord profile, or the host sends them
   an invite from a Discord chat. For friends without
   Discord, the host presses **Copy Friends' Code** and sends the code
   privately; they paste it into **F1 > Online > Invite Code**, leave
   **Direct LAN** off, then save and restart.
4. Open **Multiplayer > Player Match**. The host creates a game with an open
   public slot; the other players join it from the game list.

Use [ONLINE.txt](../scripts/packaging/ONLINE.txt) for the full
hosting and joining steps, Discord requirements, status messages, and
troubleshooting. That plain-text guide ships in the Windows download.

## If automatic hosting fails

The Windows download also includes `host-online.cmd`, which hosts from a
script window instead: close ReRevved and run it. It tries UPnP, then
NAT-PMP, and can ask for an address
friends can reach when the router does not help.
The packaged guide covers a different host, an overlay VPN (a private network
over the Internet) for a connection that stays unreachable even with a
forwarded port, such as one Internet address shared by many customers, and
`host-manual.cmd` for manual UDP port forwarding. The manual script runs the online server but
does not start the game or set up Discord's advertised address; use its invite
codes and start ReRevved yourself.

## Host or join with the launcher

Close the game and open the optional
[launcher](getting-started.md#optional-launcher).

- **Host** starts the game as the host, like **F1 > Online > Host Game**.
- **Join** takes the host's invite code. A Discord code is used for that launch
  only; a Friends' Code is saved as your invite code, as **F1 > Online >
  Invite Code** does.
- On Windows, **Check Network** tests whether your router can open the port and
  explains the result. It needs a game version whose `rexglue.exe` supports the
  network check; otherwise the launcher says so.
- If that check fails on Windows, **Host with Script** starts
  `host-online.cmd` in its own window, and **Forwarded Port or VPN** starts
  `host-manual.cmd`. Both are the scripts described above.
- **Export Logs** zips the newest game logs for a bug report. Review the zip
  before sharing it.

## Lobby size

Before creating a free-for-all Player Match or System Link lobby, choose
**F1 > Online > Max Players** and save. The limit includes the host. Choose
**4 (Default)** for the original four-row layout or **5**, **6** or **7**
for the expanded layout. The setting limits human players only.

Head-to-Head holds 2 players. Ranked, team and scenario games hold 4.

## Gameplay settings and mods

For each new multiplayer game, the host supplies AI civilization count, Resources,
Raging Barbarians, One City Challenge, the five AI bonus percentages,
Earliest Domination, Turn Limit, Starting Era, Technology Cost, AI difficulty and Game of the Week choices. AI civilization
count goes up to 6 online; it is reduced so the humans, AI civilizations and Barbarians fit in eight participants (AI = min(request, 7 - humans)). These values apply to that game without changing
the other players' saved settings. Set the host's choices before starting the game.
Always At War is a single-player setting; network games ignore it. Network
games always use normal combat speed and unit movement and show Spaceship Scenes.
The Tower of Babel and Tesla's Peace Ray artifacts affect only the player who
found them.
Joined players see these settings locked in F1. In the lobby they show the values
from when the host opened it, and the host can still change them until the game starts.
The Apollo Discovery Bonuses fix is always on and applies in network games
too (Game of the Week excepted). Each player's game grants the bonus on its own
timing, without waiting for the others.
The Backfilled Government Offers fix is also always on in network games, except
Game of the Week. Only the player who received the technology sees the offer.

While Raging Barbarians is on, Barbarians cannot capture a civilization's
capital before 3000 BC. Every player's game must support this rule, so older
builds cannot join such a game.

Every player must run the same Lua packages, versions, order, and rule content
before the game starts. The game compares active package IDs and versions plus a
checksum of the Lua loadout's content. Native DLL loadouts cannot pass this
content check.
A player who joins with a different loadout takes the host's for that game:
ReRevved turns the host's Lua packages on in the host's order, turns the
player's other packages off, and says so. The player's saved loadout is not
changed and returns when they leave the host's game. While it is matched, F2
locks mod changes.

The host does not install packages on other players' machines. Matching needs
every host package installed at the host's version; a missing package, a
different version, a native DLL mod on either side, or package content that
differs from the host's stops it, and a message names the cause. That player
can't ready up, so the host's countdown can't start until they match or leave.
The match uses the loadout the host had when the lobby opened.

Custom civilization packages must also load the same way. The game compares a
fingerprint of the loaded civilizations in ID order. It covers each package's
ID and version, its definition and the bytes of its images and music. A package
that fails to load, a changed file or a different order differs even when the
package list matches. A player with civilizations loaded also differs from a
host with none. Both players need this version or later when either uses custom
civilizations. Older builds send no fingerprint and cannot be checked.
A player with custom civilizations must receive the host content before
they can ready up.

With the same custom civilizations loaded, a player chooses one in the lobby by
moving the leader choice past the last retail leader. In the game, each player
holding a custom civilization has its names, city names, colour, portraits, era
text and rule bonuses on every player's screen. A player who leaves the choice
on Random can also get a custom civilization. Each loaded one is one more equal
entry beside the sixteen retail leaders. As in retail, two Random players never
get the same one, and Random can give a player the civilization another player
chose. AI civilizations in a multiplayer game are always retail. Players who
share a civilization take the retail duplicate colours, rows 16 and 17. A third
player sharing a civilization has the first custom civilization's colour when a
player holds it.

New-game setup waits up to 15 seconds for the host's verified settings for
that game. Missing, old, invalid, incomplete, or incompatible settings block
setup, as do different or unverified mod rules or different custom
civilizations. The game shows **Can't start this game** and logs the reason. Correct the settings or loadout before retrying.
If the settings cannot be confirmed as current, create the game again. See
[Mods](mods.md#enable-or-change-mods) to apply Lua changes after leaving a game.

This synchronization covers new games. Multiplayer save loading has not been
certified to give every player the host's saved gameplay settings. See the
[save settings file](rexglue-runtime.md#save-sidecar) for current load behavior.

## Keep the test private

Invite codes contain the password for your game. Share them only with the
players joining it. Game traffic through the online server is not encrypted
or protected against tampering. Keep the online server open only while testing
and check that any router mapping is removed afterwards. Review logs and
screenshots before sharing them.

For two game copies on one PC, use separate profiles and player IDs as shown
in the packaged guide. Do not copy one online profile's config into the other.
