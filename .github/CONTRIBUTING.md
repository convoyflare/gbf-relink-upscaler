# Contributing

Help is welcome, above all from people who play on something I don't have: **AMD Radeon, Intel Arc, other NVIDIA cards, Steam Deck, Linux, 1440p or ultrawide screens.** I have one PC with an RTX 5070 Ti and a 4K screen.

## You don't write code

[Tell me how the mod runs for you](https://github.com/convoyflare/gbf-relink-upscaler/issues/new?template=2-amd-intel-linux.yml), even when everything works. The report file from the **Help** tab is the biggest help of all.

## You write code

1. **Ask first.** Describe what you want to change with the [idea form](https://github.com/convoyflare/gbf-relink-upscaler/issues/new?template=3-idea.yml), so you don't do work that can't be used.
2. **Keep it small.** One fix or one feature per pull request.
3. **Test it on your own device**, in the game. Add `relink_hook_report.txt`, and say what you play on and what you tried.
4. Run `test\run_test.cmd` too, if you have Windows. How to build the mod is in the [README](../README.md#building-from-source).

What can't be accepted:

- **Ready-made files** such as `.dll` or `.exe`. Only source code: I build every release from it myself.
- **Game files**, or code copied from the game or from projects whose licence doesn't allow it.
- Changes to the game's own code or saves, network access, or anything that downloads or starts other programs.

Every change is read, built and tested here before it goes in. That can take a while, and I may say no. I can't check on your device whether it works, so new things for it are marked as experimental.

By sending code you agree that it is released under this project's [MIT License](../LICENSE.txt). You are named in the credits, if you like.

I use an AI assistant to write and review code ([more](../README.md#how-this-was-made)). You may use one too. Please say so, and test the result yourself.
