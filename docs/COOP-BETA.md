MechWarrior 4 Mercenaries Modernization Patch - CO-OP CAMPAIGN BETA
====================================================================

Thank you for testing! This beta lets two or more players play one
campaign together over a LAN (issue #16). It is the normal Modernization
Patch installer with the co-op option ticked; the upscaled movies are left
out to keep the download small.

So far co-op has only been tested with all games on ONE PC (host plus up to
two joiners). What we need most is a test on two (or more) separate PCs.


WHAT YOU NEED
-------------
- MechWarrior 4: Mercenaries 3.1c (MekTek, MW4Mercs.exe 51.03.01.0030) on
  every PC.
- The PCs on the same local network.
- This installer on every PC, with "Co-op campaign over the LAN" ticked.
- The host needs a campaign (a pilot that has started the campaign). Joiners
  can use any pilot; their own campaigns are not touched.


INSTALL (every PC)
------------------
1. Run MW4Mercs-ModernizationPatch-Setup-<version>.exe.
2. Pick the game folder (the one with MW4Mercs.exe). Keep "Co-op campaign
   over the LAN" ticked. Install.
3. Press Play (or use the "MechWarrior 4 Mercenaries (Windowed)" shortcut).

The first time a game hosts or joins, Windows Firewall may ask whether
MechWarrior 4 may use the network: allow it on PRIVATE networks. Without
that the PCs cannot see each other. (Co-op uses TCP/UDP port 28779; the
game's own multiplayer uses its usual DirectPlay ports.)


PLAYING
-------
1. Main Menu > Co-op Campaign.
   - Host: press Host (it hosts the campaign of the pilot you are logged in
     with).
   - Joiner: the host's game appears under JOIN (LAN) after a few seconds;
     select it and press Join.
2. Co-op Lobby: the host is the Lance Commander, joiners are lancemates.
   Joiners press Ready. The host presses Enter Campaign; the joiners' games
   follow into their own Command Center on the host's campaign.
3. Between missions everyone has their own screens. Only the host travels,
   picks contracts and launches. The host also manages the company: a
   joiner's MechLab and Free Market say so (ask the host for refits).
4. The host opens a mission and presses Launch. Every game shows "Starting
   co-op mission" and goes through the multiplayer screens on its own (this
   takes 20-40 s; joiners follow a few seconds apart). Each joiner flies one
   of the host's lancemates in that lancemate's 'Mech.
5. After the mission everyone gets the Mission Debriefing. Continue goes back
   to the Command Center for the next mission. The host's campaign is the
   real one: it is saved by the host and sent to the joiners.


WHAT TO TEST (please tell us what happened at each step)
--------------------------------------------------------
[ ] The joiner sees the host's game in the JOIN (LAN) list.
[ ] Join, Ready, Enter Campaign: the joiner ends up in the Command Center
    with the host's company name and C-Bills.
[ ] Launch: both games reach the mission (time it), the joiner is in a
    lancemate's 'Mech, both can move, fight and see each other.
[ ] Play the mission to the end (win or lose): both get the debriefing.
[ ] Continue, then a second mission.
[ ] The joiner presses Launch, MechLab or Free Market: a co-op message.
[ ] The joiner quits; the host quits (the joiner gets a notice).
[ ] With a third player, if you can.


KNOWN LIMITS
------------
- LAN only.
- Joiners cannot refit 'Mechs or trade: the host does it for them.
- A joiner's debriefing is worked out by the joiner's game and can differ
  from the host's by a few hundred C-Bills; the host's campaign is what
  counts and replaces it.
- Missions that are normally solo stay solo.
- The co-op game's name ("<host pilot> co-op") is saved as the host's
  default multiplayer server name.
- If the start takes more than a minute, the "Starting co-op mission" box
  offers Cancel, which shows the multiplayer screens.


REPORTING
---------
Post on GitHub issue #16 (MechWarrior 4 Mercenaries Modernization Patch):
what you did, what you expected and what happened, and from EVERY PC the
newest log files in the game folder:
    mw4hook-<number>.log
    mw4hook-ddraw-<number>.log
Screenshots help.


UNINSTALL
---------
Run the installer again and press Uninstall. It removes everything the
patch added (including the co-op screens) and restores the game folder.
