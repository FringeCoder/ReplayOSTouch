# ReplayOSTouch

Use a Raspberry Pi DSI touchscreen with ReplayOS on a Raspberry Pi 5, as a mirror of the HDMI picture.

ReplayOS draws only to HDMI. ReplayOSTouch does two things:

1. **Enables the touchscreen** by adding the right display overlay to ReplayOS's `config.user.txt`, which ReplayOS keeps across updates.
2. **Mirrors the HDMI picture onto it** with `dsi-mirror`, a small program that runs as a service. It reads whatever is on the HDMI output, scales it to the screen with the right aspect ratio, and turns it to landscape.

The HDMI output is not changed in any way. `dsi-mirror` only *reads* the HDMI picture. It never sets a mode, never takes control of the HDMI device and never changes its planes, so HDMI keeps its resolution and timing. That includes 240p "super resolution" modes such as 2560×240 for CRTs.

## Requirements

- Raspberry Pi 5 running 64-bit ReplayOS
- A DSI display, tested with the **Raspberry Pi Touch Display 2 (7")**. Touch Display 2 (5"), the original 7" Touch Display, and other panels via `--overlay=` should work but are untested.
- Network access on the Pi, to download the files from GitHub
- SSH access to the Pi as root

## Install

Connect to the Pi with SSH (`ssh root@<ip-of-your-replayos-pi>`) and run:

```sh
curl -fsSL https://raw.githubusercontent.com/FringeCoder/ReplayOSTouch/main/install.sh | sh
```

Then reboot once so the touchscreen is detected:

```sh
reboot
```

After the reboot, the touchscreen shows the same picture as HDMI.

The defaults are a **Touch Display 2 (7")** in the **CAM/DISP 1** connector, showing a 4:3 picture rotated for landscape use. For anything else, pass options after `sh -s --`. For example, a 5" Touch Display 2 in the CAM/DISP 0 connector, rotated the other way, rebooting automatically:

```sh
curl -fsSL https://raw.githubusercontent.com/FringeCoder/ReplayOSTouch/main/install.sh | sh -s -- --display=td2-5 --port=dsi0 --rotate=270 --reboot
```

You can run the installer again at any time with different options. It replaces its own settings instead of adding new ones.

## Options

| Option | Values | Default | Meaning |
|---|---|---|---|
| `--display=` | `td2-7`, `td2-5`, `td1` | `td2-7` | Touch Display 2 7", Touch Display 2 5", or the original 7" Touch Display |
| `--overlay=` | overlay name | none | Use any other DSI overlay from `/boot/firmware/overlays` instead of `--display`, e.g. `vc4-kms-dsi-waveshare-panel` |
| `--port=` | `dsi1`, `dsi0` | `dsi1` | Which Pi 5 connector the ribbon is in: `dsi1` = CAM/DISP 1, `dsi0` = CAM/DISP 0 |
| `--rotate=` | `0`, `90`, `180`, `270` | `90` | Rotation of the mirrored picture. The Touch Display 2 is a portrait panel, so use `90` or `270` for landscape. Pick whichever is the right way up for how your screen is mounted. |
| `--aspect=` | `4:3`, `16:9`, any `W:H`, `stretch`, `source` | `4:3` | Shape of the picture on the touchscreen. `source` uses the HDMI mode's own shape. That's wrong for "super resolution" modes like 2560×240, so `4:3` suits most retro systems. |
| `--fps=` | number | `60` | Mirror frame rate. `30` halves the CPU use. |
| `--no-mirror` | | | Only enable the touchscreen, without installing the mirror |
| `--version=` | branch, tag or commit | `main` | Install from a specific version of this repository |
| `--reboot` | | | Reboot automatically when a reboot is needed |
| `--uninstall` | | | Remove the mirror and the display setting |

## Changing settings later

Run the installer again with the new options, for example to flip the picture:

```sh
curl -fsSL https://raw.githubusercontent.com/FringeCoder/ReplayOSTouch/main/install.sh | sh -s -- --rotate=270
```

You can also edit `/etc/systemd/system/dsi-mirror.service` and run `systemctl daemon-reload && systemctl restart dsi-mirror`. Changing `--display` or `--port` needs a reboot. Mirror options take effect immediately.

## Uninstall

```sh
curl -fsSL https://raw.githubusercontent.com/FringeCoder/ReplayOSTouch/main/install.sh | sh -s -- --uninstall
reboot
```

The installer saves a copy of your original config as `/boot/firmware/config.user.txt.replayostouch.bak` the first time it runs.

## Troubleshooting

- **The touchscreen backlight is on, but it shows nothing:** check that the mirror is running with `systemctl status dsi-mirror` and `journalctl -u dsi-mirror`.
- **`no DSI display device found`, or `dmesg` shows `EREMOTEIO` / error `-121`:** the Pi can't talk to the panel. Usually the ribbon is in the other connector, so rerun with the other `--port=`. Otherwise reseat the cable.
- **The picture is upside down:** the default is `--rotate=90`. Rerun the installer with `270` to turn it the other way. This takes effect immediately, without a reboot:

  ```sh
  curl -fsSL https://raw.githubusercontent.com/FringeCoder/ReplayOSTouch/main/install.sh | sh -s -- --rotate=270
  ```

  If the picture is sideways, use `--rotate=0` or `--rotate=180`. If you installed with other options, such as `--display=` or `--port=`, repeat them in the same command.
- **Emulators slow down:** rerun with `--fps=30`.
- **It stopped working after a ReplayOS update:** a system update may replace the system partition, which removes `/usr/local/bin/dsi-mirror` and the service. The display setting in `config.user.txt` survives. Run the install command again.

## Limitations

- **Touch input is not mapped to the mirrored picture.** The touchscreen shows up as an input device (Goodix), but taps are not translated to positions in the HDMI picture.
- **Raspberry Pi 5 only.** On the Pi 5, the DSI output is a separate display device from HDMI, which lets the mirror own it without touching HDMI. On a Pi 4 both outputs share one device, so this approach does not work there.
- **CPU use.** The mirror copies the picture with the CPU. At 60 fps it uses about half of one of the Pi 5's four cores.

## How it works

`dsi-mirror` (`src/dsi-mirror.c`) uses only the Linux DRM/KMS interfaces. It needs no libraries beyond the C library.

1. It finds the HDMI device (driver `vc4`) and the DSI device (driver `drm-rp1-dsi`) under `/dev/dri`.
2. On HDMI, it reads which framebuffers the active planes show, where they are placed, and the current mode size. It opens these read-only, using `GETPLANE`, `GETFB2` and dma-buf `mmap`.
3. It combines those planes, scales them to the chosen aspect ratio, rotates the result, and page-flips it onto the DSI panel with two buffers.

## Building from source

ReplayOS has no compiler, so the installer downloads the prebuilt binary from `bin/`, together with its SHA-256 checksum. To rebuild it:

```sh
sudo apt install gcc-aarch64-linux-gnu   # Debian/Ubuntu cross compiler
make                                     # produces dsi-mirror-aarch64 and its .sha256
make bin                                 # copies both into bin/ for committing
```

Run `./dsi-mirror-aarch64 --help` on the Pi for its options. The `-v` option prints what it is mirroring.
