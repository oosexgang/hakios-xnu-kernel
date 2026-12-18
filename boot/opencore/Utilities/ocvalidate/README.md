# ocvalidate

Checks a HackiOS OpenCore `config.plist`, as OpenCorePkg's ocvalidate checks OpenCore's.

```bash
python3 Utilities/ocvalidate/ocvalidate.py out/NAME/EFI/OC/config.plist    # the config, and the files it names
python3 Utilities/ocvalidate/ocvalidate.py out/NAME/EFI                    # the same
python3 Utilities/ocvalidate/ocvalidate.py Docs/Sample.plist               # a config alone: keys, types, values
```

Each problem is one line, `ERROR` or `warning`, naming the key as `Section > Key`; a key that is not one OpenCore
knows names the one it is close to (`Timout: Timeout?`). An error stops `opencore boot`; a warning does not. The
exit code is the number of errors: 0 means ready. A file that is not a plist at all is one error, not a traceback.
`opencore validate EFI` runs the same checks, and `opencore validate EFI --json` gives them to other tools:
`{"ready": ..., "errors": [...], "warnings": [...]}`. What each check means:
[Docs/Configuration.md](../../Docs/Configuration.md), "What validation checks".
