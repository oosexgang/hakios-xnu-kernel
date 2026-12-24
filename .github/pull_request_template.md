## What changes

<!-- What the change does and why. Name the paths. -->

## How it was verified

<!-- Tick what applies, and say what was NOT checked. "Compiles", "passes the host tests" and
     "seen working on the phone" are three different things. -->

- [ ] `make check` passes
- [ ] `makedefs/verify.sh` passes (if `makedefs/` changed)
- [ ] Kernel built with `makedefs/build.sh`
- [ ] Booted on a phone: which board, which boot arguments, what the log showed

## Checklist

- [ ] No Apple files, vendor firmware, device trees or built output
- [ ] Device-specific values are in a device package, not in driver code
- [ ] A phone's package goes to the `devices` branch, not here
- [ ] Generated files are current (`make docs`, `makedefs/export.sh`)
- [ ] A new driver is off by default, checks its feature, and has a read-only first level
