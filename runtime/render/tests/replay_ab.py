#!/usr/bin/env python3
"""Two builds of toad_replay_bench on the same recordings, taking turns frame by frame on one processor, so that whatever
else the computer does, and however fast its clock runs just then, meets both alike.

  replay_ab.py <old exe> <new exe> <recording>... [--rounds 12] [--cpu 2] [-- <arguments for both>]

For each recording: what a frame costs the replaying thread in millions of cycles, each frame at its median over the rounds,
and the difference, over all rounds and over each half of them (how far the halves are apart is how far the result can be
trusted); then whether the pictures were the same, round for round. The same program given twice shows the measure's error.
"""
import argparse
import re
import statistics
import subprocess
import sys

ROUND = re.compile(r"round \d+: .* pictures (\w+)")


class Player:
    def __init__(self, exe, recording, options):
        self.process = subprocess.Popen([exe, recording, "--stepped", "--picture-every", "0", "--rounds", str(options.rounds),
                                         "--cpu", str(options.cpu), *options.rest],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        self.frames = int(self.answer(r"\d+ frames, ").split()[0])
        self.answer("round 0")

    def answer(self, what):
        for line in self.process.stdout:
            if re.match(what, line):
                return line
        sys.exit(f"{self.process.args[0]}: ended, exit {self.process.wait()}")

    def play(self):
        self.process.stdin.write("\n")
        self.process.stdin.flush()
        return int(self.answer("frame ").split()[1]) / 1e6

    def end(self):
        self.process.stdin.close()
        self.process.stdout.read()
        self.process.wait()


def pictures(exe, recording, options):
    out = subprocess.run([exe, recording, "--rounds", "1", *options.rest], capture_output=True, text=True, check=False)
    return ROUND.findall(out.stdout) if not out.returncode else [f"exit {out.returncode}"]


def cost(rounds):
    return sum(statistics.median(frame) for frame in zip(*rounds)) / len(rounds[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("old")
    parser.add_argument("new")
    parser.add_argument("recordings", nargs="+")
    parser.add_argument("--rounds", type=int, default=12)
    parser.add_argument("--cpu", type=int, default=2)
    own, rest = sys.argv[1:], []
    if "--" in own:
        rest = own[own.index("--") + 1:]
        own = own[:own.index("--")]
    options = parser.parse_args(own)
    options.rest = rest
    same = True
    for recording in options.recordings:
        players = [Player(options.old, recording, options), Player(options.new, recording, options)]
        taken = ([], [])
        for turn in range(options.rounds):
            row = ([], [])
            for frame in range(players[0].frames):
                for which in (0, 1) if (turn + frame) % 2 == 0 else (1, 0):
                    row[which].append(players[which].play())
            taken[0].append(row[0])
            taken[1].append(row[1])
        for player in players:
            player.end()
        print(recording)
        half = max(options.rounds // 2, 1)
        change = [100 * (cost(new) / cost(old) - 1)
                  for old, new in (taken, (taken[0][:half], taken[1][:half]), (taken[0][-half:], taken[1][-half:]))]
        print(f"  old {cost(taken[0]):.3f}, new {cost(taken[1]):.3f} M cycles a frame: {change[0]:+.2f} % "
              f"(halves {change[1]:+.2f}, {change[2]:+.2f})", flush=True)
        seen = [pictures(exe, recording, options) for exe in (options.old, options.new)]
        if seen[0] != seen[1]:
            same = False
            print(f"  PICTURES DIFFER: old {seen[0]}, new {seen[1]}")
    return 0 if same else 1


if __name__ == "__main__":
    sys.exit(main())
