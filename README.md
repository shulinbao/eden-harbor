<h1 align="center">Eden Harbor</h1>

<p align="center">
  The Eden emulator with OpenPak online, plus the dual-screen companion layer.
</p>

---

Eden Harbor is the **Eden** Switch emulator — Eden's own emulation mode — with **OpenPak online** (friends, matchmaking, invitations, news, cloud saves) taken from [Harbor](https://github.com/openpak/harbor), and the **dual-screen** companion layer from [Eden Duo](https://github.com/igawa6/eden-duo).

It is a fork of Harbor so Harbor's upstream updates can be merged at any time; the point is to keep Eden's emulation, not just to add a second screen.

## 登录 / Login

1. Open **Settings → OpenPak account**.
2. **Sign in** with your OpenPak email and password, or **Register** a new account (email + password + nickname).
3. Tap **Link current user** to link the firmware user to your OpenPak account.
4. Launch a game and go online.

## 已测试成功的游戏 / Tested online games

| Game | 中文 | Title ID |
|------|------|----------|
| Animal Crossing: New Horizons | 动森 | `01006F8002326000` |
| Mario Kart 8 Deluxe | 马车8 | `0100152000022000` |
| Super Smash Bros. Ultimate | 大乱斗 | `01006A800016E000` |
| Super Mario Maker 2 | 马造2 | `01009B90006DC000` |
| Super Mario Bros. Wonder | 惊奇 | `010015100B514000` |
| Clubhouse Games: 51 Worldwide Classics | 游戏大全51 | `0100E14012D9E000` |
| Diablo III: Eternal Collection | 暗黑3 | `01001B300B9BE000` |
| Mario Tennis Aces | 马里奥Aces | `0100BDE00862A000` |
| Super Mario 3D World + Bowser's Fury | 3D世界 | `010028600EBDA000` |
| Super Mario Odyssey | 奥德赛 | `0100000000010000` |

## 未能完成适配的游戏 / Not yet adapted

These games fail online because the AI assistant was unable to complete the adaptation (known broken, not user error):

| Game | 中文 | Title ID | Error |
|------|------|----------|-------|
| Big Brain Academy: Brain vs. Brain | 脑锻炼 | `0100620012D6E000` | `2306-0813` |
| Mario Strikers: Battle League | 马里奥激战前锋 | `010019401051C000` | `a network error has occurred` |
| Minecraft Dungeons II | 我的世界地下城 II | `0100A7C01B792000` | `1-BC6TA-0005` / `2-BC6TA-0005` |

## Dual screen

Eden Duo's dual-screen companion feature is included: the game runs on the main screen, and a touch companion (maps, menus, status) shows on a second display or next to the game on a single screen. Companions are separate installable `.dsmod.zip` packages — see [Eden Duo Companions](https://github.com/igawa6/eden-duo-companions).

## License

Based on [Eden](https://git.eden-emu.dev/eden-emu/eden), [Harbor](https://github.com/openpak/harbor) and [Eden Duo](https://github.com/igawa6/eden-duo), all GPL-3.0-or-later. Files with Harbor's own header are AGPL-3.0-only. See [LICENSE.txt](LICENSE.txt) and the [LICENSES](LICENSES) directory.
