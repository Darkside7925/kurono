// lx_btkeys: the bluetooth manager's private key store (keys and paired
// devices), kept in a KURONO root file through the kernel broker.
//
#pragma once
#include <linux/types.h>

#define BTK_MAX 16

struct btk_link { u8 atype; u8 addr[6]; u8 type; u8 val[16]; u8 pin_len; };
struct btk_ltk { u8 atype; u8 addr[6]; u8 type; u8 initiator; u8 enc_size; u16 ediv; u64 rand; u8 val[16]; };
struct btk_irk { u8 atype; u8 addr[6]; u8 val[16]; };
struct btk_dev { u8 atype; u8 addr[6]; u8 paired_by_user; char name[64]; u16 rdesc_len; u8 rdesc[256]; };

struct btk_store {
	int nlink; struct btk_link link[BTK_MAX];
	int nltk;  struct btk_ltk  ltk[BTK_MAX];
	int nirk;  struct btk_irk  irk[BTK_MAX];
	int ndev;  struct btk_dev  dev[BTK_MAX];
};

void lx_btkeys_reset(struct btk_store *s);
int lx_btkeys_load(struct btk_store *s);
int lx_btkeys_save(const struct btk_store *s);
struct btk_dev *lx_btkeys_dev(struct btk_store *s, const u8 *addr, u8 atype);
void lx_btkeys_link(struct btk_store *s, const u8 *addr, u8 type, const u8 *val, u8 pin_len);
void lx_btkeys_ltk(struct btk_store *s, const u8 *addr, u8 atype, u8 type, u8 initiator, u8 enc_size, u16 ediv, u64 rand, const u8 *val);
void lx_btkeys_irk(struct btk_store *s, const u8 *addr, u8 atype, const u8 *val);
void lx_btkeys_forget(struct btk_store *s, const u8 *addr);
