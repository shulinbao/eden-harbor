<h1 align="center">Eden Harbor</h1>

<p align="center">
  OpenPak's Harbor Emulator + Eden Duo's dual-screen companions.
</p>

---

Eden Harbor is a fork of **[Harbor](https://github.com/openpak/harbor)** (OpenPak's online Switch emulator, based on Eden/yuzu) with the **dual-screen companion** layer from **[Eden Duo](https://github.com/igawa6/eden-duo)** on top. Play Switch games online through OpenPak's replacement services, with a touch companion page on a second display.

This repository is a fork of Harbor so that Harbor's upstream updates can be merged at any time.

## 登录 / Login

1. Open **Settings → OpenPak account**.
2. **Sign in** with your OpenPak email and password, or **Register** a new account (email + password + nickname).
3. Tap **Link current user** to link the firmware user to your OpenPak account.
4. Launch a game and go online.

## 已测试成功的游戏 / Tested online games

These games have been tested and work online through OpenPak:

| Game | 中文 | Title ID |
|------|------|----------|
| Animal Crossing: New Horizons | 动森 | `01006F8002326000` |
| Mario Kart 8 Deluxe | 马车8 | `0100152000022000` |
| Super Smash Bros. Ultimate | 大乱斗 | `01006A800016E000` |

More games work; this list is what has been verified so far.

## 未能完成适配的游戏 / Not yet adapted

These games fail online because the AI assistant was unable to complete the adaptation (known broken, not user error):

| Game | 中文 | Title ID | Error |
|------|------|----------|-------|
| Big Brain Academy: Brain vs. Brain | 脑锻炼 | `0100620012D6E000` | `2306-0813` |
| Mario Strikers: Battle League | 马里奥激战前锋 | `010019401051C000` | `a network error has occurred` |
| Minecraft Dungeons II | 我的世界地下城 II | `0100A7C01B792000` | `1-BC6TA-0005` / `2-BC6TA-0005` |

## Dual screen

Eden Duo's dual-screen companion feature is included unchanged: the game runs on the main screen, and a touch companion (maps, menus, status) shows on a second display or next to the game on a single screen. Companions are separate installable `.dsmod.zip` packages — see [Eden Duo Companions](https://github.com/igawa6/eden-duo-companions).

## License

Based on [Harbor](https://github.com/openpak/harbor) and [Eden Duo](https://github.com/igawa6/eden-duo), both GPL-3.0-or-later. Files with Harbor's own header are AGPL-3.0-only. See [LICENSE.txt](LICENSE.txt) and the [LICENSES](LICENSES) directory.
