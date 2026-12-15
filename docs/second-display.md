# Second Mac display (superseded)

The first, unfinished version of this feature (`second_display.hpp`, one extra head, `-global ...displays=2`) was removed in c826d5e8 and
restored as **real multi-display Desktop mode** on heads 2 and 3 for any number of extra monitors: see [multi-display.md](multi-display.md).

What changed from the first design:

* Head 1 belongs to window mode's canvas ([canvas-display.md](canvas-display.md)); the extra displays use **heads 2 and 3** (VNC `:17`, `:18`).
* `-global reims-graphics-pci.displays=` is not used (the device is created with `displays=4`); the per-head sizes are the device's
  `resolution=W0xH0,W1xH1,W2xH2,W3xH3` list.
* The pointer uses the canvas's proven `WARP` + per-display tablet values; the `input-send-event` `head` argument is ignored by the tablet.
* The arrangement is set with the helper's `ARRANGE` command.
