# Boot animation

`bootanimation.zip` is the boot animation of CapivaOS, the default from the 2026-12-29 OTA. `device.mk` copies it to
`/product/media/capivaos-bootanimation.zip` and sets `ro.product.bootanim.file`, so the stock
`/system/bin/bootanimation` plays it (pc-bootlog runs that binary while Settings > System > Boot log is off).

Source: the CapivaOS branding work, `~/android/branding/bootanimation/bootanimation.zip` on the owner's machine.
Until that file landed, this was a copy of LineageOS's generated animation (`vendor/lineage/bootanimation`,
Apache-2.0), so the build kept showing the same animation.

To replace it:

```sh
cp ~/android/branding/bootanimation/bootanimation.zip device/pc/pc_x86_64/bootanimation/bootanimation.zip
```

The zip must keep its entries stored (`zip -0`), with `desc.txt` at the top: the stock animation refuses compressed
entries. Check with `unzip -v bootanimation.zip` (Method `Stored` on every line). Without the file the build goes on
and LineageOS's animation shows.
