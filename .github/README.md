# x86Sim's changed copy of iDroid

This is **not iDroid**. It is a changed version of [tiann/iDroid](https://github.com/tiann/iDroid) that
[x86Sim](https://github.com/x86sim/x86sim) builds its retail devices from. The iDroid project did not make, test or
endorse it.

- **Looking for iDroid,** its app, its releases or its help? Go to [tiann/iDroid](https://github.com/tiann/iDroid).
- **A problem with a retail device in x86Sim?** Report it to [x86Sim](https://github.com/x86sim/x86sim/issues), not to
  the iDroid project.
- **Nothing is released from here:** no app, no container image, no website. x86Sim uses the source, at the commit it
  pins.

## What is changed

The branch `x86sim` is iDroid's `main` with x86Sim's commits on it since December 2026: `ikernel` for x86-64 Linux
hosts (guest code runs under [dynarmic](https://github.com/x86sim/dynarmic)), saved translations, `gpu-host` for Linux,
and firmware preparation for more devices. `git log --first-parent x86sim` lists them; the other files are iDroid's.

## License and name

The code is under the GNU GPL, version 3 or later ([LICENSE](../LICENSE)), as iDroid's is. The name "iDroid" and its
picture belong to the iDroid project and are not licensed with the code ([TRADEMARKS.md](../TRADEMARKS.md)). They stand
in this source tree only because it is a copy of the project's; nothing built from it may carry them.
