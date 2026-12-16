#!/usr/bin/env python3
"""pl_drive.py LOG ssh ARGS...: run one power-loss write round and keep its record on the PC.

Every line from the iPad is appended to LOG and fsync'd BEFORE anything is answered. When the writer asks
"ACKREQ <n>" (it has just printed a DELETING batch), the ACK goes back only after that batch is on the PC's disk,
so a deletion can never happen without its record (round 2 lost ~13 s of stream to a stalled link)."""
import os
import subprocess
import sys

log = open(sys.argv[1], "a")
p = subprocess.Popen(sys.argv[2:], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.STDOUT, text=True, bufsize=1)
assert p.stdout is not None and p.stdin is not None
acks = 0
for line in p.stdout:
    log.write(line)
    log.flush()
    os.fsync(log.fileno())
    if line.startswith("ACKREQ "):
        try:
            p.stdin.write("ACK %s\n" % line.split()[1])
            p.stdin.flush()
            acks += 1
        except BrokenPipeError:
            break
p.wait()
print("writer ended rc=%d, %d deletion batches acknowledged" % (p.returncode, acks))
