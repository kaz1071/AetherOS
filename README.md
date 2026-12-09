# AetherOS
AetherOS is a lightweight, cyberpunk-inspired operating system designed to bring sleek neon aesthetics to low-spec computers without heavy resource usage. Engineered to run smoothly on systems with 4GB of RAM and under 28GiB of storage, it strips away unnecessary bloat while keeping fast performance, custom graphics, and clean terminal tools front and center.

## Custom desktop wallpaper

Place a PNG image named `wallpaper.png` in the repository root, then build normally:

```bash
make clean
make
make run
```

The build converts the PNG into a compact RGB565 image embedded in the kernel. Images are resized to a maximum of 1280x800 while preserving their aspect ratio; the desktop uses a centered cover crop. No PNG decoder or image process runs inside AetherOS. If `wallpaper.png` is absent, the built-in wallpaper remains available.

On EndeavourOS, install the optional conversion dependency with:

```bash
sudo pacman -S python-pillow
```

The generated `wallpaper_image.h` is a build artifact and should not be committed.
