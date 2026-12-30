// lx_btkeys: see lx_btkeys.h.
#include <linux/kernel.h>
#include <linux/string.h>
#include "lx_btkeys.h"
#include "lx_broker.h"

#define BTK_MAGIC 0x314b5442u	// "BTK1" little endian

struct btk_file {
	u32 magic;
	u32 size;
	struct btk_store s;
};

void lx_btkeys_reset(struct btk_store *s)
{
	memset(s, 0, sizeof(*s));
}

static int same_addr(const u8 *a, const u8 *b)
{
	return !memcmp(a, b, 6);
}

static void copy_addr(u8 *d, const u8 *s)
{
	memcpy(d, s, 6);
}

struct btk_dev *lx_btkeys_dev(struct btk_store *s, const u8 *addr, u8 atype)
{
	int i;

	for (i = 0; i < s->ndev; i++)
		if (same_addr(s->dev[i].addr, addr))
			return &s->dev[i];
	if (s->ndev >= BTK_MAX)
		return NULL;
	memset(&s->dev[s->ndev], 0, sizeof(s->dev[0]));
	s->dev[s->ndev].atype = atype;
	copy_addr(s->dev[s->ndev].addr, addr);
	return &s->dev[s->ndev++];
}

void lx_btkeys_link(struct btk_store *s, const u8 *addr, u8 type, const u8 *val, u8 pin_len)
{
	int i;

	for (i = 0; i < s->nlink; i++) {
		if (!same_addr(s->link[i].addr, addr))
			continue;
		s->link[i].type = type;
		memcpy(s->link[i].val, val, 16);
		s->link[i].pin_len = pin_len;
		return;
	}
	if (s->nlink >= BTK_MAX)
		return;
	i = s->nlink++;
	s->link[i].atype = 0;
	copy_addr(s->link[i].addr, addr);
	s->link[i].type = type;
	memcpy(s->link[i].val, val, 16);
	s->link[i].pin_len = pin_len;
}

void lx_btkeys_ltk(struct btk_store *s, const u8 *addr, u8 atype, u8 type,
		   u8 initiator, u8 enc_size, u16 ediv, u64 rand, const u8 *val)
{
	int i;
	u8 role = initiator ? 1 : 0;

	for (i = 0; i < s->nltk; i++) {
		if (!same_addr(s->ltk[i].addr, addr) ||
		    s->ltk[i].atype != atype ||
		    (s->ltk[i].initiator ? 1 : 0) != role)
			continue;
		s->ltk[i].type = type;
		s->ltk[i].initiator = role;
		s->ltk[i].enc_size = enc_size;
		s->ltk[i].ediv = ediv;
		s->ltk[i].rand = rand;
		memcpy(s->ltk[i].val, val, 16);
		return;
	}
	if (s->nltk >= BTK_MAX)
		return;
	i = s->nltk++;
	s->ltk[i].atype = atype;
	copy_addr(s->ltk[i].addr, addr);
	s->ltk[i].type = type;
	s->ltk[i].initiator = role;
	s->ltk[i].enc_size = enc_size;
	s->ltk[i].ediv = ediv;
	s->ltk[i].rand = rand;
	memcpy(s->ltk[i].val, val, 16);
}

void lx_btkeys_irk(struct btk_store *s, const u8 *addr, u8 atype, const u8 *val)
{
	int i;

	for (i = 0; i < s->nirk; i++) {
		if (!same_addr(s->irk[i].addr, addr))
			continue;
		s->irk[i].atype = atype;
		memcpy(s->irk[i].val, val, 16);
		return;
	}
	if (s->nirk >= BTK_MAX)
		return;
	i = s->nirk++;
	s->irk[i].atype = atype;
	copy_addr(s->irk[i].addr, addr);
	memcpy(s->irk[i].val, val, 16);
}

void lx_btkeys_forget(struct btk_store *s, const u8 *addr)
{
	int i, j;

	for (i = 0; i < s->nlink; i++)
		if (same_addr(s->link[i].addr, addr))
			s->link[i] = s->link[--s->nlink], i--;
	for (i = 0; i < s->nltk; i++)
		if (same_addr(s->ltk[i].addr, addr))
			s->ltk[i] = s->ltk[--s->nltk], i--;
	for (i = 0; i < s->nirk; i++)
		if (same_addr(s->irk[i].addr, addr))
			s->irk[i] = s->irk[--s->nirk], i--;
	for (i = 0; i < s->ndev; i++)
		if (same_addr(s->dev[i].addr, addr)) {
			for (j = i; j < s->ndev - 1; j++)
				s->dev[j] = s->dev[j + 1];
			s->ndev--;
			i--;
		}
}

int lx_btkeys_load(struct btk_store *s)
{
	static struct btk_file f;
	long n;

	lx_btkeys_reset(s);
	n = lx_broker_call(LX_KLD_OP_BT_KEY_READ, (unsigned long)&f,
			   sizeof(f), 0, 0);
	if (n != (long)sizeof(f) || f.magic != BTK_MAGIC || f.size != sizeof(f.s))
		return -1;
	if (f.s.nlink < 0 || f.s.nlink > BTK_MAX || f.s.nltk < 0 ||
	    f.s.nltk > BTK_MAX || f.s.nirk < 0 || f.s.nirk > BTK_MAX ||
	    f.s.ndev < 0 || f.s.ndev > BTK_MAX)
		return -1;
	for (int i = 0; i < f.s.ndev; i++) {
		struct btk_dev *d = &f.s.dev[i];

		if (d->rdesc_len > sizeof(d->rdesc))
			return -1;
		d->name[sizeof(d->name) - 1] = 0;
		if (d->atype > 2)
			d->atype = 0;
	}
	for (int i = 0; i < f.s.nlink; i++)
		if (f.s.link[i].atype > 2 || f.s.link[i].pin_len > 16)
			return -1;
	for (int i = 0; i < f.s.nltk; i++) {
		if (f.s.ltk[i].atype > 2 || f.s.ltk[i].enc_size > 16)
			return -1;
		/* the initiator byte is the key role. Keys saved by earlier builds already carry it. */
		f.s.ltk[i].initiator = f.s.ltk[i].initiator ? 1 : 0;
	}
	for (int i = 0; i < f.s.nirk; i++)
		if (f.s.irk[i].atype > 2)
			return -1;
	*s = f.s;
	return 0;
}

int lx_btkeys_save(const struct btk_store *s)
{
	struct btk_file f;

	if (!s || s->nlink < 0 || s->nlink > BTK_MAX || s->nltk < 0 ||
	    s->nltk > BTK_MAX || s->nirk < 0 || s->nirk > BTK_MAX ||
	    s->ndev < 0 || s->ndev > BTK_MAX)
		return -1;
	for (int i = 0; i < s->ndev; i++)
		if (s->dev[i].rdesc_len > sizeof(s->dev[i].rdesc))
			return -1;
	f.magic = BTK_MAGIC;
	f.size = sizeof(f.s);
	f.s = *s;
	if (sizeof(f) > 16384)
		return -1;
	return lx_broker_call(LX_KLD_OP_BT_KEY_WRITE, (unsigned long)&f,
			      sizeof(f), 0, 0) == (long)sizeof(f) ? 0 : -1;
}
