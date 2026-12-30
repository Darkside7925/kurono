#pragma once
// kj (kurono javascript) is a small javascript subset for scripting the desktop. a hand-written lexer
// and a recursive-descent parser build an ast, which a tree-walking evaluator runs. no libc and no
// stl. kj.cpp is not in the no-sse list in the Makefile, like kcl.cpp, so the double number type
// works. host bindings:

class KJ {
public:
    static void Init();

    // run kj source; program output (console.log etc.) is written to `out` (capped
    // at max_out, always nul-terminated). errors are captured into `out` too - kj
    // never crashes the os. returns bytes written.
    static int Execute(const char* source, char* out, int max_out);
    // run a script stored in the kvfs.
    static int ExecFile(const char* path, char* out, int max_out);

    // register the `kj` / `node` shell commands. shell_ptr is a KuronoShell*.
    static void RegisterShellCommands(void* shell_ptr);
    // shell entry: `kj <file.js>` | `kj -c "<code>"`.
    static int  cmd_kj(void* sh, int argc, const char** argv, char* out, int mx);
};
// end of file.
