"""Prepare the Vulkan campaign for the game that started this process.

Runs only while the game is open: the game holds the other end of standard
input. The build puts it beside the preparer as `run.py`.
"""

import sys

if sys.version_info < (3, 11):
    sys.exit(3)  # The game then looks for another Python.

import multiprocessing
import os
import runpy
import signal
import threading


def _end_with_the_game(game):
    try:
        while os.read(game, 4096):
            pass
    except OSError:
        pass
    # The workers are in this group and would outlive their parent.
    if hasattr(os, "killpg") and os.getpgrp() == os.getpid():
        os.killpg(os.getpid(), signal.SIGKILL)
    for worker in multiprocessing.active_children():
        worker.kill()
    os._exit(1)


if __name__ == "__main__":
    if hasattr(os, "setpgid"):
        try:
            os.setpgid(0, 0)
        except OSError:
            pass
    # Not for the workers: on Windows they would wait for this read to end.
    game = os.dup(0)
    with open(os.devnull, "rb") as nothing:
        os.dup2(nothing.fileno(), 0)
    threading.Thread(target=_end_with_the_game, args=(game,), daemon=True).start()
    runpy.run_module("tools.vulkan_scene.campaign", run_name="__main__", alter_sys=True)
