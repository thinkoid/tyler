# tyler

Single-file tiling Wayland compositor (`tyler.c`, C, dwl lineage, wlroots 0.20,
bundled SceneFX 0.5 subproject). Configured at compile time in `config.h` with
optional runtime color overrides in `~/.config/tyler/colors` (reloaded on
`SIGUSR1`).

## Design invariants

- **One binary, one `config.h`, zero machine-specific config**: output
  placement and sensor discovery (`tools/tyler-status`) adapt by policy, never
  hardcoded output or host names.
- **Everything lives in the compositor**: bar, launcher (`Mod+p`), and PNG
  screenshots are compositor-drawn. Deliberately absent: Xwayland, layer-shell,
  drag-and-drop.
- **Outputs advertise `scale: 1`**: clients self-scale for crisp pixels; never
  introduce compositor bitmap upscaling.
- **SceneFX is always the bundled subproject** (carries the symmetric corners
  patch). Install with `meson install -C build --skip-subprojects`.

## Building and testing

```sh
meson setup build
ninja -C build
meson test -C build
```

- Headless software testing: `WLR_BACKENDS=headless WLR_RENDERER_ALLOW_SOFTWARE=1`.
  Never touch or kill the live desktop compositor; kill test instances by saved
  PID only.
- Key oracles under `tests/`: `teardown-oracle.sh` (test at 2 outputs — 1
  output masks multi-monitor teardown bugs), `lock-oracle.sh`,
  `colors-oracle.sh`, `fullscreen-oracle.sh` (and `--monocle`). Perturb the
  subject to prove a new oracle goes red before trusting green.

## Public repo hygiene

- Public repository: keep hostnames, personal names, and private paths out of
  source, comments, README, and commits.
- Work on `master`, fast-forward only. Commit only on explicit instruction.
