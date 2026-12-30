// keys_test: host check of lx_btkeys parsing of damaged stored files.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "lx_btkeys.h"
#include "lx_broker.h"

static unsigned char g_file[16384];
static long g_len;

long lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1,
		    unsigned long a2, unsigned long a3)
{
	(void)a2; (void)a3;
	if (op == LX_KLD_OP_BT_KEY_READ) {
		if (g_len <= 0) return -2;
		if ((unsigned long)g_len > a1) return -34;
		memcpy((void *)a0, g_file, (size_t)g_len);
		return g_len;
	}
	if (op == LX_KLD_OP_BT_KEY_WRITE) {
		if (a1 == 0 || a1 > sizeof(g_file)) return -22;
		memcpy(g_file, (const void *)a0, (size_t)a1);
		g_len = (long)a1;
		return (long)a1;
	}
	return -38;
}

struct filehdr { u32 magic; u32 size; struct btk_store s; };

static int fails;

static void check(const char *what, int ok)
{
	printf("keys_test %-28s %s\n", what, ok ? "PASS" : "FAIL");
	if (!ok) fails++;
}

static void make_valid(void)
{
	struct btk_store s;
	memset(&s, 0, sizeof(s));
	s.ndev = 1;
	s.dev[0].atype = 0;
	memset(s.dev[0].addr, 0x11, 6);
	strcpy(s.dev[0].name, "Kbd");
	s.dev[0].rdesc_len = 4;
	s.dev[0].rdesc[0] = 0x05;
	s.nlink = 1;
	memset(s.link[0].addr, 0x11, 6);
	memset(s.link[0].val, 0x22, 16);
	struct filehdr h;
	memset(&h, 0, sizeof(h));
	h.magic = 0x314b5442u;
	h.size = sizeof(h.s);
	h.s = s;
	memcpy(g_file, &h, sizeof(h));
	g_len = (long)sizeof(h);
}

int main(void)
{
	struct btk_store out;
	struct filehdr *h = (struct filehdr *)g_file;

	make_valid();
	check("valid loads", lx_btkeys_load(&out) == 0 && out.ndev == 1 && out.nlink == 1);

	make_valid();
	h = (struct filehdr *)g_file;
	h->s.dev[0].rdesc_len = 0xFFFF;
	check("oversized rdesc refused", lx_btkeys_load(&out) != 0);

	make_valid();
	h = (struct filehdr *)g_file;
	memset(h->s.dev[0].name, 'A', sizeof(h->s.dev[0].name));
	check("unterminated name refused or fixed",
	      lx_btkeys_load(&out) != 0 || out.dev[0].name[63] == 0);

	make_valid();
	g_len = (long)sizeof(struct filehdr) + 64;
	check("oversized file refused", lx_btkeys_load(&out) != 0);

	make_valid();
	h = (struct filehdr *)g_file;
	h->s.ndev = BTK_MAX + 1;
	check("bad count refused", lx_btkeys_load(&out) != 0);

	{
		struct btk_store s;
		u8 a[6] = { 1, 2, 3, 4, 5, 6 }, v0[16], v1[16];
		memset(&s, 0, sizeof(s));
		memset(v0, 0x30, sizeof(v0));
		memset(v1, 0x40, sizeof(v1));
		lx_btkeys_ltk(&s, a, 1, 0, 0, 16, 1, 2, v0);
		lx_btkeys_ltk(&s, a, 1, 0, 1, 16, 3, 4, v1);
		check("roles kept separately", s.nltk == 2 &&
		      s.ltk[0].initiator == 0 && s.ltk[1].initiator == 1 &&
		      s.ltk[0].val[0] == 0x30 && s.ltk[1].val[0] == 0x40);
		lx_btkeys_ltk(&s, a, 1, 1, 0, 16, 5, 6, v1);
		check("same role replaced", s.nltk == 2 && s.ltk[0].val[0] == 0x40 &&
		      s.ltk[0].type == 1 && s.ltk[1].val[0] == 0x40);
		make_valid();
		h = (struct filehdr *)g_file;
		h->s = s;
		memcpy(g_file, h, sizeof(*h));
		g_len = (long)sizeof(*h);
		check("both roles save and load", lx_btkeys_load(&out) == 0 &&
		      out.nltk == 2 && out.ltk[0].initiator == 0 &&
		      out.ltk[1].initiator == 1);
	}
	{
		struct btk_store s;
		u8 a[6] = { 9, 8, 7, 6, 5, 4 };
		memset(&s, 0, sizeof(s));
		lx_btkeys_ltk(&s, a, 1, 0, 1, 16, 7, 8, (const u8 *)"0123456789abcdef");
		make_valid();
		h = (struct filehdr *)g_file;
		h->s = s;
		memcpy(g_file, h, sizeof(*h));
		g_len = (long)sizeof(*h);
		check("old single ltk role loads", lx_btkeys_load(&out) == 0 &&
		      out.nltk == 1 && out.ltk[0].initiator == 1 &&
		      !memcmp(out.ltk[0].val, "0123456789abcdef", 16));
	}

	printf("keys_test %s\n", fails ? "FAIL" : "PASS");
	return fails ? 1 : 0;
}
