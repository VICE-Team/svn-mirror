# NOTICE

This directory holds build files for the driver used in [Vice](https://github.com/VICE-Team/svn-mirror) (`vice/src/lib/libusbsiddrv`), which I update when needed.  
Only `Makefile.am` and this file live in this directory. Driver sources come from the [src](https://github.com/LouDnl/USBSID-Pico-driver/tree/master/src) directory of [USBSID-Pico driver](https://github.com/LouDnl/USBSID-Pico-driver), `README.md` and `LICENSE` come from repository root.

To fill this directory with a complete VICE driver, run from the repository root:
```shell
test/ci/sync_vice.sh
```
It copies `src/*.cpp`, `src/*.h`, `README.md` and `LICENSE` into this directory, the copies are ignored by git.  
Every release also has a ready to use archive `USBSID-Pico-driver-vice-<version>` with the same files.
