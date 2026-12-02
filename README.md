# RA2 Native

**Command & Conquer: Red Alert 2 and Yuri's Revenge running natively on Android.**
Static recompilation of the original x86 game (`gamemd.exe`, Yuri's Revenge 1.001) into ARM64: no Winlator, no Box64, no emulator at run time.

> [!IMPORTANT]
> **No game files are included.** This project contains only tools and a runtime. You need your own legally obtained copy of the game (for example the Steam / EA *Command & Conquer Red Alert 2 and Yuri's Revenge*).

Status: **early work**. The lifter (shared with [RA3 Native](https://github.com/blackorange-sketch/RA3-Native)) translates the game; the Android runtime is being adapted from RA3 Native. See [docs/PLAN.md](docs/PLAN.md).

## How it works

```
gamemd.exe ──► analyser + lifter (tools/) ──► C++ per function ──► clang ──► libra2native.so
                                                                              │
              Android runtime (runtime/): Win32 · DirectDraw → OpenGL ES · DirectSound · Bink · input · sockets
```

One recompiled `gamemd.exe` runs both games: Yuri's Revenge, and the original Red Alert 2 campaign and skirmish through the RA2 rules and maps.

GitHub Actions does the work: it fetches the owner's game executable from a private location, runs the lifter and compiles the generated code. Generated code and game files are never committed or published.

## License

GPL-3.0. Command & Conquer, Red Alert and Yuri's Revenge are trademarks of Electronic Arts; this project is not affiliated with EA.
