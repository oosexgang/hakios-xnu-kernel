import os
import sys

from .OpenCore import main

try:
    sys.exit(main())
except BrokenPipeError:
    # (the output piped into a command that stopped reading, as head does: not an error of OpenCore's)
    os.dup2(os.open(os.devnull, os.O_WRONLY), sys.stdout.fileno())
    sys.exit(0)
