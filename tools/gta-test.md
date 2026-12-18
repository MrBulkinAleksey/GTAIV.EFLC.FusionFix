# GTA IV test session over SSH

The Linux desktop runs Steam with the user's usual Proton settings. The development host runs the client commands below. Both ends need Python 3.9+ and OpenSSH. The example uses an SSH alias named `dev` and the existing development checkout specified by `REMOTE` in gta_test.py. Change the alias to your normal SSH destination. For a different checkout update both the download path and REMOTE.

## On the gaming desktop

Keep Steam signed in. Verify a normal launch first, including any Rockstar prompts. Enable Skip Menu in FusionFix for automatic entry where supported. In plugins/GTAIV.EFLC.FusionFix.ini set the following and restart the game if running.

```ini
[DEBUG]
DebugServerPort = 5051
DebugServerAllowWrite = 0
```

If 5051 is already forwarded, keep the old tunnel open and append `--reuse-forward` to the connect command. Otherwise use a host entry without an additional RemoteForward for that port. From a terminal in the graphical session run

```sh
scp dev:/home/alexey/fusionfix-reflection-neutral-brightness/tools/gta_test.py ~/gta_test.py
python3 -I ~/gta_test.py connect dev
```

For a custom port use `scp -P PORT` and `connect dev -p PORT`. Append `--flatpak` for Flatpak Steam. Keep this terminal open. Ctrl+C disconnects without stopping the game.

Only add `--allow-stop` for a disposable test session. Stop sends SIGTERM to one matching process and may lose unsaved progress. It requires pidfd support, a matching GTAIV.exe process name and Steam app ID in its environment. A Proton setup that hides these can report an empty PID list while the game runs. The debug server's scene response is a separate readiness check.

## On the development host

From the checkout run

```sh
python3 -I tools/gta_test.py status
python3 -I tools/gta_test.py start
python3 -I tools/gta_test.py wait --seconds 180
python3 -I tools/gta_test.py capture log/first-drive
```

Start requests Steam app 12210. Wait polls for the player character. It cannot dismiss launcher prompts or select saves. Keep the game visible and allow streaming and shader warm-up to finish before measuring. Capture creates a new directory with scene.json, frame.png, gpu.json and cpu.json. GPU and CPU samples are sequential. The GPU profile covers the passes instrumented by FusionFix. For DX12 helper timings also check UpscalerHelper.log. If one measurement fails, earlier files remain available.

For an opted-in stop use `python3 -I tools/gta_test.py stop`. Check status and Steam before relaunching. Launch requests have a 90-second cooldown.

## Compare a live shot

Run `python3 -I tools/gta_test.py compare log/street-01` on the development host from ordinary gameplay with DXR active and debug view 0. Use a fresh directory. This only requires the 5051 forward. Leave the game visible and avoid changing settings during capture.

The command holds the camera, clock and weather and slows game time. It captures the baseline, independent Hybrid (21) and independent Path Tracing (22). It waits for fresh helper timing blocks after each switch, including two 60-frame blocks in each independent mode. Scene files and screenshots can still differ slightly due to moving traffic. CPU measurements use 60 frames per mode so that slow paths are less likely to time out. Compare the GPU profile separately from the helper duration, which is already part of the frame.

For an A/B comparison, run once with `RayTracingRasterDisable = 0` and again with `1792` in a fresh directory after reloading the INI. Keep the same viewpoint and lighting. The script records the mask in camera.json and summary.json and checks it against independent GPU samples. The optional bounce field contains the latest secondary ray statistics from this run. The script also records `RayTracingRasterExperiments`. Compare the default `114` with `118` (clouds off), `122` (NRD off) and `126` (both off). Use the `clouds`, `NRD` and `compact` counts in the bounce log to confirm activation over each 60-frame window. Compilation or adaptive changes can produce mixed windows. Compare ray counts and bounce times at equal pressure.

The command temporarily updates `RayTracingIndependentCamera` and requests a return to view 0, the original INI value and normal controls on exit. If the connection breaks, check the original value in camera.json, restore it in the INI and restart the game if controls remain frozen.

## Access

Start, status and optional stop travel on SSH standard streams through a private socket at ~/.fusionfix-test/control.sock. No TCP launcher port or remote shell on the gaming desktop is required. The agent accepts only these three fixed commands. Use a trusted development host. The separate existing FusionFix debug port forwarded to 127.0.0.1:5051 has no authentication and is accessible to other local processes there. Even with memory writes disabled it supports INI edits, game controls and screenshots. Keep it off public interfaces and disconnect after testing.

## Per-frame diagnostics

Enable `RayTracingRayCounters = 1` under `[DEBUG]` for a short diagnostic run. The compare command writes `frames.csv` in each independent mode folder when the helper tail contains detailed samples. It also includes window summaries in `summary.json`. To extract all recorded rows from a saved helper log without connecting to the game, use a fresh output filename.

```sh
python3 tools/gta_test.py frames GTAIV.EFLC.FusionFix.UpscalerHelper.log frames.csv
```

Rows join the CPU scene build with GPU readback by frame number and scene epoch. A missing build or asynchronous timestamp leaves blank fields. GPU intervals may overlap compute work. See [independent frame diagnostics](dxr-scene.md#independent-frame-diagnostics) for sampling and timing limits.
