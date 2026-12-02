#!/usr/bin/env python3
"""Runs a program under a pseudo-terminal and copies everything it prints to a file, line by
line as it comes (a program writing to a file buffers its output, and loses it if it is
stopped). Usage: pty_log.py <log file> <program> [args...]"""
import os
import pty
import sys

log = open(sys.argv[1], "wb", buffering=0)
pid, fd = pty.fork()
if pid == 0:
    os.execv(sys.argv[2], sys.argv[2:])
while True:
    try:
        data = os.read(fd, 4096)
    except OSError:
        break
    if not data:
        break
    log.write(data)
os.waitpid(pid, 0)
