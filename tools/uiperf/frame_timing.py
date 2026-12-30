#!/usr/bin/env python3
# the gui loop's frame timing as arithmetic: how many pictures a second an app gets that draws all the time, by the
# length of its turn (wake, draw, hand in). old = kurono.wl.commitpoke=0 kurono.wl.earlycb=0 kurono.pace.keepgrid=0.
# a frame holds the gui lock for HOLD; old callbacks went out CB after its start, new ones at its start. an old loop with
# nothing to draw looked again at the next whole millisecond and began a new grid there. times in us.
import random
P, HOLD, CB, N = 4166.7, 1050.0, 550.0, 40000
def run(turn, new, seed=1):
    r = random.Random(seed); s = d = 0.0; phase = r.random() * 1000; starts = []
    for _ in range(N):
        starts.append(s)
        t = turn * (1 + r.gauss(0, .08)) + r.expovariate(1 / 120.0)          # a little uneven, as drawing is
        got = max(s + (0 if new else CB) + t, s + HOLD)
        if new:
            due = d + P; woke = got + 30
            n = max(due, woke); d = due if n <= due + P else n
        else:
            if got <= s + HOLD: n = s + P
            else:
                k = int((got - phase) // 1000) + 1; n = max(phase + k * 1000, s + P)
        s = n
    # the screen: a refresh without a frame that is new since the last one
    miss = tot = 0; i = 0; v = P / 3; last = -1
    while v < starts[-1]:
        while i + 1 < N and starts[i + 1] + HOLD <= v: i += 1
        tot += 1; miss += i == last; last = i; v += P
    return (N - 1) * 1e6 / (starts[-1] - starts[0]), miss * 1000.0 / tot
if __name__ == '__main__':
    print('turn us | old fps  missed/1000 | new fps  missed/1000')
    for t in (500, 1000, 1500, 2000, 2500, 3000, 3300, 3600, 4000, 5000):
        a, b = run(t, False), run(t, True); print('%7d | %7.0f %12.0f | %7.0f %12.0f' % (t, *a, *b))
