// host test of src/system/update_set.h: g++ -std=c++17 -g -fsanitize=address,undefined
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "../../src/system/update_set.h"
using namespace UpdSet;
static int fails = 0, total = 0;
#define CHECK(x) do { total++; if (!(x)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

static const std::string H(64, 'a');
static bool parse(const std::string& s, Manifest* m) {
    const char* err = "";
    char* b = (char*)malloc(s.size() ? s.size() : 1);   // exact size, so asan sees an overread
    memcpy(b, s.data(), s.size());
    bool ok = Parse(b, (uint32_t)s.size(), m, &err);
    free(b);
    return ok;
}

int main() {
    static Manifest m;
    std::string good = "KUPDATE 1\nserial 7\nversion 1.2\nfile KURONO.EFI 100 " + H + "\nfile GIT.ELF 5 " + H + "\n";
    CHECK(parse(good, &m));
    CHECK(m.serial == 7 && m.count == 2 && !strcmp(m.f[1].name83, "GIT     ELF") && m.f[1].size == 5 && m.f[1].sha[0] == 0xaa);
    const char* bad[] = { "file KURONO.KFS 5 ", "file KBOOT.CFG 5 ", "file ../GIT.ELF 5 ", "file git.elf 5 ",
                          "file LONGNAME1.ELF 5 ", "file GIT.ELF 0 ", "file GIT.ELF 4294967296 ", "file GIT.ELF 999999999 " };
    for (const char* b : bad) CHECK(!parse("KUPDATE 1\nserial 7\nfile KURONO.EFI 1 " + H + "\n" + b + H + "\n", &m));
    CHECK(!parse("KUPDATE 1\nserial 7\nfile GIT.ELF 5 " + H + "\n", &m));                 // no loader
    CHECK(!parse("KUPDATE 1\nfile KURONO.EFI 5 " + H + "\n", &m));                        // no serial
    CHECK(!parse("KUPDATE 1\nserial 7\nfile KURONO.EFI 5 abcd\n", &m));
    CHECK(!parse(good + "file GIT.ELF 5 " + H + "\n", &m));                               // twice
    CHECK(!parse("KUPDATE 2\n" + good, &m));
    for (size_t n = 0; n < good.size(); n++) parse(good.substr(0, n), &m);                // cut at every byte
    srand(1);
    for (int i = 0; i < 200000; i++) {
        std::string s = good;
        for (int k = rand() % 6; k >= 0; k--) s[rand() % s.size()] = (char)rand();
        if (parse(s, &m)) for (int k = 0; k < m.count; k++) { char a[12]; if (!eq(m.f[k].name, "KURONO.EFI") && !AltName(m.f[k].name83, 1, a)) { fails++; break; } }
    }

    char a[12];
    CHECK(AltName("GIT     ELF", 1, a) && !strcmp(a, "GIT     EL1"));
    CHECK(AltName("MUSLLIBCSO ", 2, a) && !strcmp(a, "MUSLLIBCSO2"));
    CHECK(!AltName("GIT     ELF", 0, a));
    CHECK(!AltName("KURONO  KFS", 1, a));
    CHECK(IsSetName("GIT     EL1", 1) && !IsSetName("GIT     EL1", 2) && !IsSetName("GIT     ELF", 1));
    CHECK(SetOfSlot("KSLOTA.EFI") == 1 && SetOfSlot("KSLOTB.EFI") == 2 && SetOfSlot("EMBEDDED") == 0 && SetOfSlot(nullptr) == 0);
    CHECK(!strcmp(TargetSlot(""), "KSLOTA.EFI") && !strcmp(TargetSlot("KSLOTA.EFI"), "KSLOTB.EFI") && !strcmp(TargetSlot("KSLOTB.EFI"), "KSLOTA.EFI"));
    CHECK(!Refuse(1, 0, 0) && !Refuse(5, 3, 5));
    CHECK(Refuse(3, 3, 3) && Refuse(2, 3, 3) && Refuse(4, 3, 5) && Refuse(0, 0, 0));
    printf("%d checks, %d failed\n", total, fails);
    return fails ? 1 : 0;
}
