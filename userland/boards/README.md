# Phones

A directory for each phone: `board.dts`, what the phone is, and `soc.dtsi`, what its chip is. `tools/boards.py list`
names them, `tools/boards.py check` checks them, and `tools/boards.py gen` writes the tables the userland is built with
(`user_boards.h`). `_template/` is the form to start a new one from; `board.h` is the list of what may be said.
