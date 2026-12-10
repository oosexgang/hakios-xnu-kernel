"""What the commands say and ask."""
from __future__ import annotations


class Stop(Exception):
    """A command stops here, with this said."""


def say(text: str = ''):
    print(text, flush=True)


def step(text: str):
    say(f'\n== {text}')


def yes(ask, question: str) -> bool:
    return ask(f'{question} [y/N] ').strip().lower() in ('y', 'yes')
