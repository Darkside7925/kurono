#!/usr/bin/env python3
"""kbuild_resolve - map an upstream module name to the .c files its Kbuild
would compile, against the PINNED kernel config.

The KLD census needs 300+ drivers, far more than hand-typed DRVSRCS_ entries.
This resolves a module name generically from the kernel's own build files:

    <name>-y      += a.o b.o \\      (a composite module's own objects)
    <name>-objs   := a.o b.o
    <name>-$(CONFIG_FOO) += c.o      (only when FOO is =y/=m in autoconf.h)
    obj-$(CONFIG_FOO) += <name>.o    (a single-file module; FOO must be on)
    <name>-y      += $(other-y)      (a variable, expanded - i915's gem/)
    include $(src)/sub/Kbuild        (a fragment of the same module - nouveau)

It reads the build file of every directory under the given ones, choosing the
way scripts/Makefile.build does: Kbuild when present, else Makefile. An
included file is read in the caller's variable scope with $(src) still the
module dir, because that is how nouveau composes one 721-object module from 60
Kbuild fragments. Simple $(VAR) references in object lists are expanded; make
FUNCTION calls are not (see expand()).

    kbuild_resolve.py --linux DIR --autoconf FILE --dirs D1 D2 ... NAME
        -> prints the source paths relative to DIR, one per line
        -> exit 0 resolved, 3 not found, 2 usage/tree error

    kbuild_resolve.py ... --info NAME
        -> prints "dir<TAB>makepath<TAB>enabled<TAB>n" (enabled = the module's
           own obj-$(CONFIG_*) line is on; empty for a pure <name>-y module)

    kbuild_resolve.py ... --audit LIST
        -> a preflight for a census list (same format): one line per problem,
           exit 1 if any. It reports a name that does not resolve, a source
           the tree lacks (a generated header is not a source - a missing .c
           is), and a name DECLARED IN MORE THAN ONE DIRECTORY (the resolver
           would merge those objects and silently measure a mix).

The census passes the result as DRVSRCS_<name> on the make command line, so the
Makefile stays the single build definition and no hand-typed list can drift.
"""
import os
import re
import sys


def load_config(path):
    cfg = {}
    with open(path, errors="replace") as f:
        for line in f:
            m = re.match(r"#define\s+(CONFIG_\w+)\s+(.*)", line)
            if not m:
                continue
            name, val = m.group(1), m.group(2).strip()
            if name.endswith("_MODULE"):
                cfg[name[:-7]] = "m"
            elif val == "1":
                cfg.setdefault(name, "y")
    return cfg


def logical_lines(path, cfg=None):
    """Makefile lines with continuations joined, comments stripped and the
    simple `ifneq/ifeq/ifdef/ifndef ... endif` blocks that guard driver object
    lists evaluated. Upstream uses them for optional pieces (xhci's DBGCAP,
    debugfs); ignoring the guard compiles objects the real build would skip,
    which breaks the census with a redefinition or a phantom symbol.

    Only the forms kbuild uses for config are understood: a bare variable, or a
    literal compared against `y`/`m`. Anything else is treated as unknown and
    the block is INCLUDED, which is the safe side for a census (an extra object
    adds references, it does not hide a real one).
    """
    if cfg is None:
        cfg = {}
    buf = ""
    stack = []          # each entry True/False: are we inside an included block

    def truth(expr):
        # truth() answers "does the ifeq condition hold", so an ifneq block is
        # included when `not truth(...)`. kbuild spells the arguments in
        # parentheses: ifeq ($(CONFIG_X),y), ifneq ($(filter y,$(A) $(B)),).
        s = expr.strip()
        if s.startswith("(") and s.endswith(")"):
            s = s[1:-1].strip()
        # $(filter y,$(A) $(B) ...)[,] : "is any of these equal to y". the
        # trailing comma is ifneq's separator from its empty second argument.
        m = re.match(r"^\$\(filter\s+(\w+)\s*,(.*?)\)\s*(,.*)?$", s)
        if m:
            want, rest = m.group(1), m.group(2)
            names = re.findall(r"\$\((\w+)\)", rest)
            return any(cfg.get(n) == want for n in names)
        # a bare $(VAR) compared with a literal, as in ifeq ($(CONFIG_X),y), has to be
        # tested before the generic "$(" case. Otherwise the literal gets the answer
        # "unknown, so include it", and objects the real build skips get compiled, for
        # example macb_ptp.o when CONFIG_MACB_USE_HWSTAMP is off.
        m = re.match(r"^\$\((\w+)\)$", s)
        if m:
            return cfg.get(m.group(1)) in ("y", "m")
        parts = [p.strip() for p in s.split(",")]
        var = parts[0] if parts else ""
        mv = re.match(r"^\$\((\w+)\)$", var)
        vm = mv.group(1) if mv else var
        if len(parts) == 2 and parts[1] in ("y", "m", '"y"', '"m"'):
            return cfg.get(vm) == parts[1].strip('"')
        if len(parts) == 2:
            # ifeq ($(CONFIG_X),) holds when absent: kbuild writes a config-off
            # variable as empty/undefined.
            return cfg.get(vm) in (None, "")
        if s.startswith("$("):
            return True     # unknown form: include (safe side for a census)
        return cfg.get(vm) in ("y", "m")

    def active():
        return all(stack)

    try:
        f = open(path, errors="replace")
    except OSError:
        return
    with f:
        for raw in f:
            line = raw.split("#", 1)[0].rstrip("\n")
            s = line.strip()
            if s.startswith("ifneq") or s.startswith("ifeq"):
                _, _, rest = s.partition(s.split()[0])
                yes = truth(rest) if s.startswith("ifeq") else not truth(rest)
                # ifeq/ ifneq with identical literals is a common kbuild idiom
                # for a "never" block; truth() above evaluates the config form.
                stack.append(yes if active() else False)
                continue
            if s.startswith("ifdef") or s.startswith("ifndef"):
                var = s.split(None, 1)[1].strip() if len(s.split()) > 1 else ""
                v = cfg.get(var) not in (None, "")
                stack.append((v if s.startswith("ifdef") else not v)
                             if active() else False)
                continue
            if s.startswith("else") and stack:
                stack[-1] = not stack[-1] and all(stack[:-1])
                continue
            if s.startswith("endif") and stack:
                stack.pop()
                continue
            if line.endswith("\\"):
                buf += line[:-1] + " "
                continue
            buf += line
            if buf.strip():
                if active():
                    yield buf.strip()
            buf = ""
    if buf.strip() and active():
        yield buf.strip()


# <name>-y := ..., <name>-objs := ..., <name>-$(CONFIG_X) += ...
MODLINE = re.compile(
    r"^([A-Za-z0-9_.\-]+)-(y|objs|\$\((\w+)\))\s*(\+=|:=|\?=|=)\s*(.*)$")
# obj-$(CONFIG_X) += <name>.o ...
OBJLINE = re.compile(r"^obj-\$\((\w+)\)\s*\+?=\s*(.*)$")
# a plain make variable: FULL_AMD_PATH := $(src)/../, nvif-y is handled above.
VARMOD = re.compile(r"^([A-Za-z0-9_]+)\s*(\+=|:=|\?=|=)\s*(.*)$")
# include $(src)/nvkm/Kbuild, -include ...: kbuild reads the included file in
# the SAME variable scope with $(src) still the module dir. nouveau builds one
# module from 60 such fragments; ignoring the include loses its whole tree.
INCLUDE = re.compile(r"^-?include\s+(.+)$")


# a string made only of simple variable references and literal text
SIMPLE_REFS = re.compile(r"(?:\$[({][A-Za-z0-9_.\-]+[)}]|[^$])*$")


def expand(s, variables):
    """Expand the simple $(NAME)/${NAME} references make would expand, using
    the variables collected while reading this kbuild file (and the files it
    includes).

    A make FUNCTION call ($(addprefix dir/,a.o b.o), $(filter ...)) is NOT
    evaluated: we cannot, and rewriting the simple references inside it would
    corrupt the text - it turned amdgpu's `$(addprefix $(AMD_PM_PATH)/,$(PM_MGR))`
    into the bogus path ".../pm/,amdgpu_dpm.o", while the other members of the
    list looked like they were in amdgpu's own dir. Such a string is returned as
    is, and its tokens simply never match the object path pattern."""
    for _ in range(8):
        if not SIMPLE_REFS.fullmatch(s):
            return s
        new = re.sub(r"\$[({]([A-Za-z0-9_.\-]+)[)}]",
                     lambda m: variables.get(m.group(1), ""), s)
        if new == s:
            break
        s = new
    return s


def build_file_for(root):
    """kbuild's own choice (scripts/Makefile.build): Kbuild if the directory
    has one, else Makefile. Upstream nouveau ships Kbuild, not Makefile."""
    for name in ("Kbuild", "Makefile"):
        p = os.path.join(root, name)
        if os.path.isfile(p):
            return p
    return None


def build_lines(path, cfg, root, variables, consumed, linux=None, stack=None):
    """logical_lines plus kbuild's include: an included file is read in place,
    in the caller's variable scope, and its objects stay relative to `root`
    (the module dir), which is exactly how nouveau's fragments are written."""
    if stack is None:
        stack = set()
    rp = os.path.realpath(path)
    if rp in stack:
        return
    stack = stack | {rp}
    for line in logical_lines(path, cfg):
        m = INCLUDE.match(line.strip())
        if not m:
            yield line
            continue
        for tok in expand(m.group(1), variables).split():
            p = tok if os.path.isabs(tok) else os.path.join(root, tok)
            if not os.path.isfile(p) and linux:
                alt = os.path.join(linux, tok)
                if os.path.isfile(alt):
                    p = alt
            if not os.path.isfile(p):
                continue
            consumed.add(os.path.realpath(p))
            for l in build_lines(p, cfg, root, variables, consumed, linux, stack):
                yield l


def scan(dirs, cfg, linux=None):
    """Return {module: {'makepath','dir','enabled','objs':[(path,mk)]}}."""
    mods = {}
    # per-build-file include dirs, from its ccflags-y -I$(src)/... lines, which
    # is exactly what the real in-tree build adds (komeda: ../include; i915:
    # many; octeontx2's nic: -I$(srctree)/drivers/.../af).
    incdirs = {}
    # build files reached through `include`: they are fragments of the includer,
    # not modules of their own, so the walk must not read them again (their
    # object paths are relative to the includer's dir).
    consumed = set()

    def includes_for(mk, root):
        if mk in incdirs:
            return incdirs[mk]
        got = []
        variables = {"src": root, "srctree": linux or root,
                     "objtree": linux or root}
        for line in build_lines(mk, cfg, root, variables, set(), linux):
            if not re.match(r"^(ccflags|CFLAGS_[\w.]*|subdir-ccflags)[\w-]*\s*[:+]?=",
                            line):
                continue
            for m in re.finditer(r"-I\s*(\S+)", line):
                p = expand(m.group(1), variables)
                if "$(" in p:
                    continue
                p = p if os.path.isabs(p) else os.path.join(root, p)
                got.append(os.path.normpath(p))
        incdirs[mk] = got
        return got

    def add(name, mk, root, obj, enabled, kind):
        cfile = os.path.join(root, obj[:-2] + ".c")
        e = mods.setdefault(
            name, {"name": name, "makepath": mk, "dir": root, "enabled": enabled,
                   "objs": [], "comp": False, "inc": [], "dirs": set()}
        )
        e["dirs"].add(root)
        # the same module's obj- line and <name>-y line agree on the directory;
        # an obj-$(CONFIG) hit with the option ON is the authoritative enable.
        if enabled:
            e["enabled"] = True
        if kind == "comp":
            e["comp"] = True
        for p in includes_for(mk, root):
            if p not in e["inc"]:
                e["inc"].append(p)
        if all(p != cfile for p, _ in e["objs"]):
            e["objs"].append((cfile, mk))

    for d in dirs:
        # sorted so the walk order (and which declaration of a duplicated module
        # name is seen first) does not depend on the filesystem's readdir order.
        for root, dnames, _files in os.walk(d):
            dnames.sort()
            mk = build_file_for(root)
            if mk is None or os.path.realpath(mk) in consumed:
                continue
            variables = {"src": root, "srctree": linux or root,
                         "objtree": linux or root}
            for line in build_lines(mk, cfg, root, variables, consumed, linux):
                # obj-$(CONFIG_X) += a.o is checked FIRST: it also matches
                # MODLINE's <name>-$(var) form with name "obj", which would
                # register a bogus module called "obj" and, worse, swallow the
                # line before the real module name is read.
                m = OBJLINE.match(line)
                if m:
                    var, rest = m.groups()
                    # record the name even when the option is OFF: the census
                    # exists to report the drivers the pinned config does not
                    # enable yet (they still have to compile), so "resolvable"
                    # must not depend on the config. `enabled` says which.
                    on = cfg.get(var) in ("y", "m")
                    for o in expand(rest, variables).split():
                        if o.endswith(".o"):
                            add(o[:-2], mk, root, o, on, "obj")
                    continue
                m = MODLINE.match(line)
                if m:
                    name, kind, var, op, rest = m.groups()
                    if name in ("obj", "lib", "mod", "builtin"):
                        continue
                    val = expand(rest, variables)
                    if kind in ("y", "objs"):
                        key = name + "-" + kind
                        if op == "+=":
                            variables[key] = (variables.get(key, "") + " " +
                                              val).strip()
                        elif op == "?=":
                            variables.setdefault(key, val)
                        else:
                            variables[key] = val
                    if var and cfg.get(var) not in ("y", "m"):
                        continue
                    for o in val.split():
                        if o.endswith(".o"):
                            add(name, mk, root, o, False, "comp")
                    continue
                m = VARMOD.match(line)
                if m:
                    name, op, rest = m.groups()
                    val = expand(rest, variables)
                    if op == "+=":
                        variables[name] = (variables.get(name, "") +
                                           " " + val).strip()
                    elif op == "?=":
                        variables.setdefault(name, val)
                    else:
                        variables[name] = val
    return mods


def final_objs(e):
    """The .c list for a module. A composite module (<name>-y := a.o) has its
    own objects and no <name>.c exists (snd-hda-intel-y := hda_intel.o), so
    those win; a single-file module's list is just its obj- hit <name>.c."""
    own = [p for p, _ in e["objs"] if os.path.basename(p)[:-2] != e["name"]]
    if e["comp"] and own:
        return own
    return [p for p, _ in e["objs"]]


def choose(name, mods, linux):
    """Return the module record for `name` (or None).

    The scan keys modules by name and MERGES the objects of every declaration
    of that name. That is right for the usual case (one dir holds the obj- line,
    the same dir the <name>-y line), but a name declared in two different dirs
    would silently mix two unrelated modules. --audit reports those; a name the
    census relies on must be unambiguous, or the list/resolver is wrong."""
    return mods.get(name)


def main(argv):
    linux = ac = None
    dirs = []
    info = False
    index = from_index = audit = None
    name = None
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--linux":
            i += 1
            linux = argv[i]
        elif a == "--autoconf":
            i += 1
            ac = argv[i]
        elif a == "--dirs":
            i += 1
            dirs = [d for d in argv[i].split(",") if d]
            continue
        elif a == "--info":
            info = True
        elif a == "--index":
            index = True
        elif a == "--from-index":
            i += 1
            from_index = argv[i]
        elif a == "--audit":
            i += 1
            audit = argv[i]
        elif a.startswith("--"):
            sys.stderr.write("kbuild_resolve: unknown option %s\n" % a)
            return 2
        else:
            name = a
        i += 1

    # one scan for the whole census: write every module's record as TSV.
    if index:
        if not linux or not ac:
            sys.stderr.write("kbuild_resolve: --index needs --linux and --autoconf\n")
            return 2
        if not os.path.isdir(os.path.join(linux, "include", "linux")):
            sys.stderr.write("kbuild_resolve: no kernel tree at %s\n" % linux)
            return 2
        if not os.path.isfile(ac):
            sys.stderr.write("kbuild_resolve: no autoconf at %s\n" % ac)
            return 2
        dirs = dirs or ["drivers", "sound", "net", "fs", "block", "lib"]
        dirs = [d if os.path.isabs(d) else os.path.join(linux, d) for d in dirs]
        mods = scan(dirs, load_config(ac), linux)
        # subsystem<TAB>enabled<TAB>sources<TAB>include-dirs, keyed by name
        for n in sorted(mods):
            e = mods[n]
            objs = final_objs(e)
            rel = [os.path.relpath(p, linux) for p in objs]
            rel = [p for p in rel if not p.startswith("..")]
            if not rel:
                continue
            sub = os.path.relpath(e["dir"], linux)
            inc = [os.path.relpath(p, linux) for p in e["inc"]]
            inc = [p for p in inc if not p.startswith("..")]
            print("%s\t%s\t%d\t%s\t%s" % (n, sub, 1 if e["enabled"] else 0,
                                          " ".join(rel), " ".join(inc)))
        return 0

    # preflight a driver list: resolve every name, every source must exist, and
    # the name must not be declared by two different build files.
    if audit:
        if not linux or not ac:
            sys.stderr.write("kbuild_resolve: --audit needs --linux and --autoconf\n")
            return 2
        if not os.path.isdir(os.path.join(linux, "include", "linux")):
            sys.stderr.write("kbuild_resolve: no kernel tree at %s\n" % linux)
            return 2
        if not os.path.isfile(ac):
            sys.stderr.write("kbuild_resolve: no autoconf at %s\n" % ac)
            return 2
        dirs = dirs or ["drivers", "sound", "net", "fs", "block", "lib"]
        dirs = [d if os.path.isabs(d) else os.path.join(linux, d) for d in dirs]
        mods = scan(dirs, load_config(ac), linux)
        try:
            f = open(audit, errors="replace")
        except OSError as ex:
            sys.stderr.write("kbuild_resolve: %s\n" % ex)
            return 2
        seen = set()
        problems = 0
        with f:
            for line in f:
                line = line.split("#", 1)[0].strip()
                if not line:
                    continue
                n = line.split()[0]
                if n in seen:
                    continue
                seen.add(n)
                e = mods.get(n)
                if e is None:
                    print("NOTFOUND\t%s" % n)
                    problems += 1
                    continue
                if len(e.get("dirs", ())) > 1:
                    print("AMBIGUOUS\t%s\t%s" % (n, " ".join(sorted(
                        os.path.relpath(d, linux) for d in e["dirs"]))))
                    problems += 1
                for p in final_objs(e):
                    if not os.path.isfile(p):
                        print("NOFILE\t%s\t%s" % (n, os.path.relpath(p, linux)))
                        problems += 1
        sys.stderr.write("audit: %d drivers, %d problem(s)\n"
                         % (len(seen), problems))
        return 1 if problems else 0

    # resolve one name from a snapshot written by --index (no tree walk).
    if from_index:
        if not name:
            sys.stderr.write("kbuild_resolve: --from-index needs a NAME\n")
            return 2
        try:
            with open(from_index, errors="replace") as f:
                for line in f:
                    if line.startswith("#"):
                        continue
                    p = line.rstrip("\n").split("\t")
                    if len(p) < 4:
                        continue
                    if p[0] == name:
                        print("%s\t%s\t%s\t%s"
                              % (p[1], p[2], p[3], p[4] if len(p) > 4 else ""))
                        return 0
        except OSError as ex:
            sys.stderr.write("kbuild_resolve: %s\n" % ex)
            return 2
        sys.stderr.write("kbuild_resolve: no module '%s' in the index\n" % name)
        return 3

    if not linux or not ac or not name:
        sys.stderr.write(__doc__ or "usage\n")
        return 2
    if not os.path.isdir(os.path.join(linux, "include", "linux")):
        sys.stderr.write("kbuild_resolve: no kernel tree at %s\n" % linux)
        return 2
    if not os.path.isfile(ac):
        sys.stderr.write("kbuild_resolve: no autoconf at %s\n" % ac)
        return 2
    if not dirs:
        dirs = ["drivers", "sound", "net", "fs", "kernel", "lib", "crypto"]
    dirs = [d if os.path.isabs(d) else os.path.join(linux, d) for d in dirs]
    cfg = load_config(ac)
    mods = scan(dirs, cfg, linux)
    e = choose(name, mods, linux)
    if e is None:
        sys.stderr.write("kbuild_resolve: no module '%s' under %s\n"
                         % (name, " ".join(dirs)))
        return 3
    rel = [os.path.relpath(p, linux) for p in final_objs(e)]
    rel = [p for p in rel if not p.startswith("..")]
    if info:
        inc = [os.path.relpath(p, linux) for p in e["inc"]]
        inc = [p for p in inc if not p.startswith("..")]
        print("%s\t%s\t%d\t%d\t%s"
              % (os.path.relpath(e["dir"], linux),
                 os.path.relpath(e["makepath"], linux),
                 1 if e["enabled"] else 0, len(rel), " ".join(inc)))
        return 0
    for p in rel:
        print(p)
    return 0 if rel else 3


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
