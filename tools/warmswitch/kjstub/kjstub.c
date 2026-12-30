// kjstub main: print to com1, find kexec_jump_back_entry= in the multiboot2
// cmdline, then bounce back to linux forever. the round counter lives in
// our own memory, so a growing count on the serial log shows that linux
// swapped our pages out and back in intact

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

extern u64 kj_jump_back(u64 entry);

static volatile u64 rounds;
static const u64 cookie_init = 0x4b4a535455424b4aUL;
static volatile u64 cookie = 0x4b4a535455424b4aUL;

static inline void outb(unsigned short port, u8 v)
{
	__asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline u8 inb(unsigned short port)
{
	u8 v;
	__asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
	return v;
}

// com1 is already set up by linux; just poll the transmit holding bit
static void putc_serial(char c)
{
	for (int i = 0; i < 100000; i++)
		if (inb(0x3fd) & 0x20)
			break;
	outb(0x3f8, (u8)c);
}

static void puts_serial(const char *s)
{
	while (*s) {
		if (*s == '\n')
			putc_serial('\r');
		putc_serial(*s++);
	}
}

static void puthex(u64 v)
{
	static const char digits[] = "0123456789abcdef";
	char buf[19];
	buf[0] = '0';
	buf[1] = 'x';
	for (int i = 0; i < 16; i++)
		buf[2 + i] = digits[(v >> (60 - 4 * i)) & 0xf];
	buf[18] = 0;
	puts_serial(buf);
}

static void putdec(u64 v)
{
	char buf[21];
	int i = 20;
	buf[i] = 0;
	do {
		buf[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v && i > 0);
	puts_serial(&buf[i]);
}

// multiboot2 cmdline tag is type 1
static const char *mb2_cmdline(u64 mbi)
{
	u32 total = *(u32 *)mbi;
	u64 p = mbi + 8;
	while (p < mbi + total) {
		u32 type = *(u32 *)p;
		u32 size = *(u32 *)(p + 4);
		if (type == 0)
			break;
		if (type == 1)
			return (const char *)(p + 8);
		p += (size + 7) & ~7UL;
	}
	return 0;
}

// value of "key<hex or decimal>" in the cmdline, 0 when absent
static u64 find_num(const char *s, const char *key)
{
	for (; s && *s; s++) {
		int k = 0;
		while (key[k] && s[k] == key[k])
			k++;
		if (key[k])
			continue;
		const char *h = s + k;
		u64 v = 0;
		if (h[0] == '0' && h[1] == 'x') {
			for (h += 2;; h++) {
				char c = *h;
				if (c >= '0' && c <= '9')
					v = (v << 4) | (u64)(c - '0');
				else if (c >= 'a' && c <= 'f')
					v = (v << 4) | (u64)(c - 'a' + 10);
				else
					break;
			}
		} else {
			for (; *h >= '0' && *h <= '9'; h++)
				v = v * 10 + (u64)(*h - '0');
		}
		return v;
	}
	return 0;
}

// the kurono ram mailbox (PROTOCOL.md 7.3) in the first page of the first
// kurono.ramwin window, so kswitch's reader gets tested too
struct mailbox {
	char magic[8];
	u32 version;
	u32 seq;
	u32 status;
	u32 wdt_secs;
	u64 uptime_ms;
	u64 heartbeat_ms;
	u64 jump_back_entry;
	char reason[256];
	char result[1024];
};

static void copy_str(char *dst, const char *src, int max)
{
	int i = 0;
	for (; src[i] && i < max - 1; i++)
		dst[i] = src[i];
	for (; i < max; i++)
		dst[i] = 0;
}

static void write_mailbox(u64 base, u32 seq, u32 status, u64 back)
{
	if (!base)
		return;
	struct mailbox *m = (struct mailbox *)base;
	copy_str(m->magic, "KWSMBOX", 8);
	m->magic[7] = '1';
	m->version = 1;
	m->seq = seq;
	m->status = status;
	m->wdt_secs = 0;
	m->uptime_ms = 0;
	m->heartbeat_ms = 0;
	m->jump_back_entry = back;
	copy_str(m->reason, status == 3 ? "kjstub simulated panic" : "kjstub round done", 256);
	copy_str(m->result, "kjstub test image", 1024);
}

static u64 find_jump_back(const char *s)
{
	static const char key[] = "kexec_jump_back_entry=0x";
	for (; s && *s; s++) {
		int k = 0;
		while (key[k] && s[k] == key[k])
			k++;
		if (key[k])
			continue;
		u64 v = 0;
		for (const char *h = s + k;; h++) {
			char c = *h;
			if (c >= '0' && c <= '9')
				v = (v << 4) | (u64)(c - '0');
			else if (c >= 'a' && c <= 'f')
				v = (v << 4) | (u64)(c - 'a' + 10);
			else if (c >= 'A' && c <= 'F')
				v = (v << 4) | (u64)(c - 'A' + 10);
			else
				break;
		}
		return v;
	}
	return 0;
}

static void halt_forever(void)
{
	for (;;)
		__asm__ volatile("cli; hlt");
}

void kjstub_main(u32 magic, u32 mbi)
{
	puts_serial("\n[kjstub] entered, mb2 magic=");
	puthex(magic);
	puts_serial(" mbi=");
	puthex(mbi);
	puts_serial("\n");
	if (magic != 0x36d76289) {
		puts_serial("[kjstub] bad multiboot2 magic, halting\n");
		halt_forever();
	}
	const char *cl = mb2_cmdline(mbi);
	puts_serial("[kjstub] cmdline: ");
	puts_serial(cl ? cl : "(none)");
	puts_serial("\n");
	u64 back = find_jump_back(cl);
	if (!back) {
		puts_serial("[kjstub] no kexec_jump_back_entry=, halting\n");
		halt_forever();
	}
	// the cmdline lives in the mbi, which is swapped out while linux
	// runs; read what we need now
	u64 mbox = find_num(cl, "kurono.ramwin=");
	u64 panic_round = find_num(cl, "kjstub.panic=");
	for (;;) {
		rounds++;
		u32 status = (panic_round && rounds >= panic_round) ? 3 : 2;
		write_mailbox(mbox, (u32)rounds, status, back);
		puts_serial("[kjstub] round ");
		putdec(rounds);
		puts_serial(status == 3 ? ": simulated panic, mailbox status 3" : ": mailbox status 2");
		puts_serial(", jumping back to linux at ");
		puthex(back);
		puts_serial("\n");
		u64 next = kj_jump_back(back);
		puts_serial("[kjstub] re-entered from linux, rounds so far=");
		putdec(rounds);
		puts_serial(cookie == cookie_init ? " cookie ok" : " COOKIE BAD");
		puts_serial(", next return entry ");
		puthex(next);
		puts_serial("\n");
		back = next;
	}
}
// end of file.
