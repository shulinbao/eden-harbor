<h1 align="center">Eden Harbor</h1>

<p align="center">
  The Eden emulator with OpenPak online, plus the dual-screen companion layer.
</p>

---

Eden Harbor is the **Eden** Switch emulator — Eden's own emulation mode — with **OpenPak online** (friends, matchmaking, invitations, news, cloud saves) taken from [Harbor](https://github.com/openpak/harbor), and the **dual-screen** companion layer from [Eden Duo](https://github.com/shulinbao/eden-duo).

It is a fork of Harbor so Harbor's upstream updates can be merged at any time; the point is to keep Eden's emulation, not just to add a second screen.

## Login

1. Open **Settings → OpenPak account**.
2. **Sign in** with your OpenPak email and password, or **Register** a new account (email + password + nickname).
3. Tap **Link current user** to link the firmware user to your OpenPak account.
4. Launch a game and go online.

> **Remember to turn off the emulator's Airplane Mode!** (Settings → Airplane Mode) With Airplane Mode on, the emulated console never gets a network connection and games cannot go online.

## Tested online games

| Game | Title ID |
|------|----------|
| Animal Crossing: New Horizons | `01006F8002326000` |
| Mario Kart 8 Deluxe | `0100152000022000` |
| Super Smash Bros. Ultimate | `01006A800016E000` |
| Super Mario Maker 2 | `01009B90006DC000` |
| Super Mario Bros. Wonder | `010015100B514000` |
| Clubhouse Games: 51 Worldwide Classics | `0100E14012D9E000` |
| Diablo III: Eternal Collection | `01001B300B9BE000` |
| Mario Tennis Aces | `0100BDE00862A000` |
| Super Mario 3D World + Bowser's Fury | `010028600EBDA000` |
| Super Mario Odyssey | `0100000000010000` |
| Splatoon 3 | `0100C2500FC20000` |
| Kirby's Dream Buffet | `0100A8E016236000` |
| Mario Party Superstars | `01006FE013472000` |

## Not yet fixed upstream

These games fail online because of upstream OpenPak issues that are not yet fixed (known broken, not user error):

| Game | Title ID | Error |
|------|----------|-------|
| Big Brain Academy: Brain vs. Brain | `0100620012D6E000` | `2306-0813` |
| Mario Strikers: Battle League | `010019401051C000` | `a network error has occurred` |
| Minecraft Dungeons II | `0100A7C01B792000` | `1-BC6TA-0005` / `2-BC6TA-0005` |
| ARMS | `01009B500007C000` | `A-AABQA-1020`: the joining player disconnects after one online match (reproduced on Harbor v0.4.4 as well; upstream OpenPak / switch-nex) |

## Friend invitations

- MyPage friend lists, friend profile images and sending invitations work (verified with Mario Party Superstars).
- A friend invitation that arrives through the OpenPak push becomes an Android notification with the sender and the game. Tap it to open the invited game; a game that is already running is ended first.
- Notifications need Eden Harbor running with its OpenPak connection up (a game booted or the game library loaded). Invitations that arrive while the app is closed stay in the console's invitation inbox and can still be accepted later from MyPage.

## Dual screen

Eden Duo's dual-screen companion feature is included: the game runs on the main screen, and a touch companion (maps, menus, status) shows on a second display or next to the game on a single screen. Companions are separate installable `.dsmod.zip` packages — see [Eden Duo Companions](https://github.com/shulinbao/eden-duo-companions).

## License

Based on [Eden](https://git.eden-emu.dev/eden-emu/eden), [Harbor](https://github.com/openpak/harbor) and [Eden Duo](https://github.com/shulinbao/eden-duo), all GPL-3.0-or-later. Files with Harbor's own header are AGPL-3.0-only. See [LICENSE.txt](LICENSE.txt) and the [LICENSES](LICENSES) directory.
