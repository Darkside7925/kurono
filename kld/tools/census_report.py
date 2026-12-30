#!/usr/bin/env python3
"""census_report - turn census_all.sh's tables into kld/CENSUS.md.

The census is the single source of truth for how far the shim is from "almost
any upstream Linux driver loads and works". This report answers, in order:

  1. how much of the driver world was even measured (build ok / blocked /
     compile fail / not in this tree), and how much of it the pinned config
     enables today;
  2. per subsystem, what fraction of the external symbols a driver needs is
     provided for real (imported upstream core + hand-written shim);
  3. the phase-2 work queue ranked by how many drivers need each symbol - one
     implementation unblocks the most driver code per unit of work;
  4. the closest drivers (build ok, nothing missing, fewest stubbed) and the
     ones that do not compile at all, with the reason.

Inputs are written by tools/census_all.sh:
  --tsv   driver rows:  driver build subsystem enabled needed real stubbed
                        stubdata missing note
  --syms  symbol rows:  driver symbol state

Usage: census_report.py --tsv build/census.tsv --syms build/census_syms.tsv \
                        --out CENSUS.md --kernel 6.12.99
"""
import argparse
import collections
import datetime
import os
import sys

BUILD_OK = "ok"


def read_rows(path):
    rows = []
    if not os.path.isfile(path):
        return rows
    with open(path, errors="replace") as f:
        for line in f:
            if not line.strip() or line.startswith("#"):
                continue
            p = line.rstrip("\n").split("\t")
            if len(p) < 10:
                continue
            d, build, sub, en, needed, real, stub, stubdata, miss, note = p[:10]
            try:
                rows.append({
                    "driver": d, "build": build, "sub": sub,
                    "enabled": en == "1",
                    "needed": int(needed), "real": int(real),
                    "stubbed": int(stub), "stubdata": int(stubdata),
                    "missing": int(miss), "note": note,
                })
            except ValueError:
                continue
    return rows


def read_syms(path):
    syms = []
    if not os.path.isfile(path):
        return syms
    with open(path, errors="replace") as f:
        for line in f:
            if not line.strip() or line.startswith("#"):
                continue
            p = line.rstrip("\n").split("\t")
            if len(p) < 3:
                continue
            syms.append((p[0], p[1], p[2]))
    return syms


def cls_of(sub):
    """Group a driver directory into the subsystem the report lists it under."""
    if not sub or sub in ("-", "0", ""):
        return "unknown"
    parts = [x for x in sub.split("/") if x]
    if not parts:
        return "other"
    if parts[0] == "drivers" and len(parts) >= 3:
        # drivers/net/ethernet/<vendor...> -> net/ethernet; drivers/usb/... -> usb
        return "/".join(parts[1:3])
    if parts[0] == "sound" and len(parts) >= 3:
        return "/".join(parts[:3])       # sound/pci/hda, sound/usb
    return "/".join(parts[:2])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tsv", required=True)
    ap.add_argument("--syms", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--kernel", default="")
    ap.add_argument("--top", type=int, default=120,
                    help="how many symbols in the ranked work queue")
    a = ap.parse_args()

    rows = read_rows(a.tsv)
    syms = read_syms(a.syms)

    now = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
    out = []
    w = out.append

    w("# KLD census")
    w("")
    w("How far the compatibility layer is from *almost any upstream Linux driver "
      "loads and works*.")
    w("Report generated %s from the tables written by "
      "`kld/tools/census_all.sh`; kernel `%s`; one row per driver. "
      "Machine-readable tables: `kld/build/census.tsv` "
      "(drivers) and `kld/build/census_syms.tsv` (per symbol)."
      % (now, a.kernel or "?"))
    w("")
    w("State of every external symbol a driver references from outside itself:")
    w("")
    w("| state | meaning |")
    w("|---|---|")
    w("| **implemented** | provided for real: hand-written `lx_emul/kimpl` shim "
      "or an unmodified upstream core linked in |")
    w("| **core** | provided by an imported upstream `Linux` object (lib/, "
      "net/ethernet, ...) |")
    w("| **stubbed** | only an auto-generated aborting stub exists - the phase-2 "
      "work queue |")
    w("| **stubdata** | referenced from an executable section but never "
      "called: the code reads its value or computes its address. If it is "
      "data (the usual case), a function stub corrupts it and it must become a "
      "real data provider; if it is a function whose address is passed on, the "
      "stub only aborts when it is invoked |")
    w("| **missing** | nobody provides it; the container cannot link |")
    w("")
    w("A symbol whose address is only *stored* in a data table (the common "
      "ops-table function pointer: `R_X86_64_64` in `.data.rel.ro`) and never "
      "called is plain **stubbed**, not **stubdata**: the stub aborts only if "
      "that pointer is invoked, which is the normal contract for a "
      "not-yet-implemented function. It is counted as work, not as corruption.")
    w("")

    if not rows:
        w("_No rows: the census has not run yet._")
        with open(a.out, "w") as f:
            f.write("\n".join(out) + "\n")
        return 0

    # 1. the drivers in the census, counted by build result.
    by_build = collections.Counter(r["build"] for r in rows)
    ok = [r for r in rows if r["build"] == BUILD_OK]
    en = [r for r in rows if r["enabled"]]
    # FAIL(compile:N) rows differ only in the error count; group them.
    def bclass(b):
        if b == BUILD_OK:
            return "ok"
        if b.startswith("FAIL(compile"):
            return "FAIL(compile)"
        if b.startswith("FAIL(source"):
            return "FAIL(source)"
        if b.startswith("ok(empty"):
            return "ok(empty)"
        return b
    byclass = collections.Counter(bclass(r["build"]) for r in rows)
    w("## The measured world")
    w("")
    w("| | drivers |")
    w("|---|---|")
    w("| listed | %d |" % len(rows))
    w("| built (census ok) | %d |" % len(ok))
    # a built driver can still corrupt data: it reads a symbol as data, but only a function
    # stub exists for it. The census runs with KLD_DATA_LENIENT=1, so such a driver still
    # builds and is measured. It must get a real provider before it runs. Count drivers, not
    # references.
    sd_drivers = {d for d, s, st in syms if st == "stubdata"}
    ok_names = {r["driver"] for r in ok}
    w("| built, but reads a data symbol behind a function stub | %d |"
      % len(sd_drivers & ok_names))
    w("| compiled, but nothing to measure: the pinned config makes every "
      "object empty | %d |"
      % byclass.get("ok(empty)", 0))
    w("| blocked: data symbols need real providers | %d |"
      % byclass.get("BLOCKED(data-stub)", 0))
    w("| FAIL(compile): the driver does not build against the shim yet | %d |"
      % byclass.get("FAIL(compile)", 0))
    w("| FAIL(source): the Kbuild lists a source this kernel tree lacks | %d |"
      % byclass.get("FAIL(source)", 0))
    for b, n in sorted(byclass.items()):
        if b in (BUILD_OK, "BLOCKED(data-stub)", "FAIL(compile)",
                 "FAIL(source)", "ok(empty)"):
            continue
        w("| %s | %d |" % (b, n))
    w("| enabled by the pinned config today | %d (%d%%) |"
      % (len(en), 100 * len(en) // max(len(rows), 1)))
    w("")
    w("Every row is a census result, not a script error. `notfound`: the list "
      "names a module this tree does not have. `FAIL(source)`: it is in the "
      "tree but its Kbuild lists a `.c` the tree lacks (usually a generated "
      "file the real build creates, sometimes a genuinely missing source - the "
      "row names it). `FAIL(compile)`: the source does not compile against the "
      "shim yet. `ok(empty)`: it compiled, but every object was empty, so the "
      "row measured no symbols and is not counted as built.")
    w("")

    # why a driver does not compile: the first error says which wall it hit. This
    # matters because most failures are NOT shim gaps: a driver the pinned config
    # leaves OFF has headers that emit `static inline` stubs (redefinition),
    # layout under a different config (no member named), or a generated header
    # that only the real build produces (No such file). Only the ones marked
    # "shim/arch" are the compatibility layer's problem.
    def why(note):
        n = (note or "").lower()
        if "redefinition of" in n:
            return "redefinition: a config-off header emitted a static inline stub"
        if "has no member named" in n:
            return "struct layout: the field only exists under another config"
        if "no such file" in n:
            return "missing generated header (the real build generates it)"
        if "undeclared" in n:
            return "undeclared symbol: a config-gated declaration is off"
        if "impossible constraint" in n:
            return "inline asm the userspace toolchain cannot assemble"
        return "other"
    fails = [r for r in rows if r["build"].startswith("FAIL(compile")]
    if fails:
        whyc = collections.Counter(why(r["note"]) for r in fails)
        w("Why the %d FAIL(compile) drivers do not build (they are still rows):"
          % len(fails))
        w("")
        w("| cause | drivers |")
        w("|---|---|")
        for cause, n in sorted(whyc.items(), key=lambda kv: -kv[1]):
            w("| %s | %d |" % (cause, n))
        off = sum(1 for r in fails if not r["enabled"])
        w("")
        w("%d of the %d are drivers the pinned `kld.config` leaves **off**; "
          "measuring them is still valuable (the compile failure itself is the "
          "result) but their work is config coverage, not shim work." %
          (off, len(fails)))
        w("")
        w("The error text and the `N` in `FAIL(compile:N)` are whichever "
          "diagnostics make -j6 had reported when it aborted; parallel "
          "scheduling can pick a different file on a re-run, so read them as a "
          "sample of the failure. A row's class (`FAIL`) and every `ok` row's "
          "symbol numbers reproduce exactly.")
        w("")

    # 2. per subsystem
    w("## Coverage per subsystem")
    w("")
    w("Coverage is real symbols / needed symbols over the drivers that built, so "
      "a driver that fails to compile does not drag the subsystem's number.")
    w("")
    w("| subsystem | drivers | built | needed | real | stubbed | missing | "
      "coverage |")
    w("|---|---|---|---|---|---|---|---|")
    groups = collections.defaultdict(list)
    for r in rows:
        groups[cls_of(r["sub"])].append(r)
    for g in sorted(groups, key=lambda k: -len(groups[k])):
        gr = groups[g]
        gok = [r for r in gr if r["build"] == BUILD_OK]
        need = sum(r["needed"] for r in gok)
        real = sum(r["real"] for r in gok)
        stub = sum(r["stubbed"] for r in gok)
        miss = sum(r["missing"] for r in gok)
        cov = (100 * real // need) if need else 0
        w("| %s | %d | %d | %d | %d | %d | %d | %d%% |"
          % (g, len(gr), len(gok), need, real, stub, miss, cov))
    need = sum(r["needed"] for r in ok)
    real = sum(r["real"] for r in ok)
    stub = sum(r["stubbed"] for r in ok)
    miss = sum(r["missing"] for r in ok)
    w("| **all** | **%d** | **%d** | **%d** | **%d** | **%d** | **%d** | "
      "**%d%%** |"
      % (len(rows), len(ok), need, real, stub, miss,
         (100 * real // need) if need else 0))
    w("")

    # 3. the work queue of stubbed symbols, ranked by how many drivers need each one.
    need_count = collections.defaultdict(set)   # symbol -> drivers needing it
    state_of = collections.defaultdict(set)     # symbol -> states seen
    sub_of = collections.defaultdict(set)       # symbol -> subsystems
    sub_by_driver = {r["driver"]: cls_of(r["sub"]) for r in rows}
    for d, s, st in syms:
        if st in ("stubbed", "stubdata", "missing"):
            need_count[s].add(d)
            state_of[s].add(st)
        if s in need_count:
            sub_of[s].add(sub_by_driver.get(d, "other"))
    ranked = sorted(need_count, key=lambda s: (-len(need_count[s]), s))
    w("## The phase-2 work queue, by how many drivers need a symbol")
    w("")
    w("One real implementation unblocks the most driver code per unit of work. "
      "`stubdata` symbols are the corrupting class and must become real data, "
      "not a function stub. `implemented`/`core` symbols are not listed here - "
      "they are done.")
    w("")
    w("| # | symbol | state | drivers | subsystem |")
    w("|---|---|---|---|---|")
    for i, s in enumerate(ranked[:a.top], 1):
        st = "/".join(sorted(state_of[s]))
        subs = ", ".join(sorted(sub_of[s])[:3])
        if len(sub_of[s]) > 3:
            subs += ", +%d" % (len(sub_of[s]) - 3)
        w("| %d | `%s` | %s | %d | %s |"
          % (i, s, st, len(need_count[s]), subs))
    if len(ranked) > a.top:
        w("")
        w("_%d more symbols in `kld/build/census_syms.tsv`._"
          % (len(ranked) - a.top))
    w("")

    # group the same ranking by subsystem: what each subsystem is waiting for.
    # `sub_of` is a set per symbol, so the per-subsystem lists were built in
    # set-iteration order and the sort tie-break was unstable - two identical
    # censuses produced reordered reports. Break ties by name for a stable diff.
    w("### By subsystem")
    w("")
    by_sub = collections.defaultdict(list)
    for s in ranked:
        for g in sorted(sub_of[s]):
            by_sub[g].append(s)
    for g in sorted(by_sub, key=lambda k: (-len(need_count[by_sub[k][0]]), k)):
        syms_g = by_sub[g]
        top = sorted(syms_g, key=lambda s: (-len(need_count[s]), s))[:8]
        w("- **%s**: %d symbols, top: %s"
          % (g, len(syms_g),
             ", ".join("`%s`(%d)" % (s, len(need_count[s])) for s in top)))
    w("")

    # 4. drivers, closest first
    w("## Drivers, closest to usable first")
    w("")
    w("A driver is close when it builds, nothing is missing, and few symbols are "
      "stubbed. `real/needed` is the real coverage; stubbed is the remaining "
      "work for that driver. A row with `needed=0` measured nothing (the pinned "
      "config compiled every object to nothing, or it is a helper with no "
      "external use); it is listed separately below and is not counted here.")
    w("")
    w("| driver | build | subsystem | needed | real | stubbed | stubdata | "
      "missing | coverage |")
    w("|---|---|---|---|---|---|---|---|---|")
    def close_key(r):
        # nothing missing, then the smallest remaining work (stub + stubdata)
        # first, then the biggest real coverage; a needed=0 helper last. Name
        # last so two censuses of the same tree produce the same order.
        return (r["missing"], r["needed"] == 0,
                r["stubbed"] + r["stubdata"], -r["real"], r["driver"])
    for r in sorted(ok, key=close_key):
        cov = (100 * r["real"] // r["needed"]) if r["needed"] else 0
        w("| %s | %s | %s | %d | %d | %d | %d | %d | %d%% |"
          % (r["driver"], r["build"], r["sub"], r["needed"], r["real"],
             r["stubbed"], r["stubdata"], r["missing"], cov))
    w("")

    empty = [r for r in rows if r["build"].startswith("ok(empty")]
    if empty:
        w("### Compiled, but nothing to measure")
        w("")
        w("These compiled, but the pinned config left every object empty (a "
          "`#if IS_ENABLED(CONFIG_...)` around the whole file) or the module is "
          "metadata only, so they reference no external symbol. They are not "
          "counted as built: turn their config on (or pick a config that "
          "compiles the code) to measure them.")
        w("")
        w("| driver | subsystem | note |")
        w("|---|---|---|")
        for r in sorted(empty, key=lambda r: r["driver"]):
            w("| %s | %s | %s |" % (r["driver"], r["sub"],
                                    (r["note"] or "").replace("|", "\\|")))
        w("")

    bad = [r for r in rows
           if r["build"] != BUILD_OK and not r["build"].startswith("ok(empty")]
    if bad:
        w("## Not building yet")
        w("")
        w("| driver | build | reason |")
        w("|---|---|---|")
        for r in sorted(bad, key=lambda r: r["driver"]):
            reason = r["note"] or r["build"]
            reason = reason.replace("|", "\\|")
            w("| %s | %s | %s |" % (r["driver"], r["build"], reason))
        w("")

    w("## Re-running")
    w("")
    w("```sh")
    w("kld/tools/census_all.sh                 # the whole list, ~< 1 h at -j6")
    w("kld/tools/census_all.sh e1000e r8169    # a few drivers")
    w("RESUME=1 kld/tools/census_all.sh        # continue an interrupted run")
    w("```")
    w("")
    w("Driver list: `kld/config/census_drivers.txt`. A name needs no Makefile "
      "entry: the source list is resolved from the kernel's own Kbuild "
      "Makefiles (`kld/tools/kbuild_resolve.py`) against the pinned config, "
      "honouring `Kbuild`, `include` and simple variables the way the in-tree "
      "build does.")
    w("")
    w("Preflight the list before a long run (it reports a name that does not "
      "resolve, a source the tree lacks, and a name two build files declare, "
      "which the resolver would otherwise merge):")
    w("")
    w("```sh")
    w("python3 kld/tools/kbuild_resolve.py --linux <tree> \\")
    w("  --autoconf kld/build/kgen/include/generated/autoconf.h \\")
    w("  --audit kld/config/census_drivers.txt")
    w("```")
    w("")

    with open(a.out, "w") as f:
        f.write("\n".join(out) + "\n")
    print("census_report: wrote %s (%d drivers, %d symbols in the queue)"
          % (a.out, len(rows), len(ranked)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
