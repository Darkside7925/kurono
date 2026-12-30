// lx_emul: data and address-taken symbols the bluetooth core needs.

#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/wait_bit.h>
#include <linux/jump_label.h>
#include <crypto/rng.h>
#include <net/protocol.h>
#include <net/sock.h>
#include <linux/net.h>
#include <linux/proc_fs.h>
#include <linux/suspend.h>
#include <linux/security.h>
#include <linux/delay.h>
#include <linux/filter.h>
#include <linux/netlink.h>
#include <linux/capability.h>
#include <linux/cgroup.h>
#include <net/cls_cgroup.h>

#include "lx_kshim.h"

// kernel/sched/wait_bit.c
int bit_wait(struct wait_bit_key *word, int mode)
{
	schedule();
	return signal_pending_state(mode, current) ? -EINTR : 0;
}

// crypto/rng.c: the default rng, backed by the host's getrandom
static int bt_rng_generate(struct crypto_rng *tfm, const u8 *src, unsigned int slen,
			   u8 *dst, unsigned int dlen)
{
	lx_os_random(dst, dlen);
	return 0;
}

static struct {
	struct rng_alg alg;
	struct crypto_rng rng;
} bt_rng = { .alg = { .generate = bt_rng_generate } };

struct crypto_rng *crypto_default_rng;

int crypto_get_default_rng(void)
{
	bt_rng.rng.base.__crt_alg = &bt_rng.alg.base;
	crypto_default_rng = &bt_rng.rng;
	return 0;
}

void crypto_put_default_rng(void) { }

// hidp drops the two session socket files on teardown; the manager's sockets
// share one fake file whose count is parked high, so only the drop counts.
void fput(struct file *file)
{
	if (file)
		atomic_long_dec(&file->f_count);
}

// no ipv4 in this container; sock.c only looks protocols up
struct net_protocol __rcu *inet_protos[MAX_INET_PROTOS];

DEFINE_STATIC_KEY_MAYBE(CONFIG_INIT_ON_ALLOC_DEFAULT_ON, init_on_alloc);
int overflowgid = 65534;
unsigned int sysctl_net_busy_read;

// socket families register here; the manager creates its sockets through
// bt_sock_family (there is no socket syscall layer in the container).
const struct net_proto_family *lx_bt_family;

int sock_register(const struct net_proto_family *ops)
{
	if (ops->family == PF_BLUETOOTH)
		lx_bt_family = ops;
	return 0;
}

void sock_unregister(int family)
{
	if (family == PF_BLUETOOTH)
		lx_bt_family = NULL;
}

// no /proc here: registration succeeds, nothing is listed
struct proc_dir_entry *proc_create_net_data(const char *name, umode_t mode,
		struct proc_dir_entry *parent, const struct seq_operations *ops,
		unsigned int state_size, void *data)
{
	static long dummy;
	return (struct proc_dir_entry *)&dummy;
}

// no system sleep, lsm, cgroup or capabilities inside the container
int security_sk_alloc(struct sock *sk, int family, gfp_t priority) { return 0; }
void security_sk_free(struct sock *sk) { }
void security_sk_clone(const struct sock *sk, struct sock *newsk) { }
void security_sock_graft(struct sock *sk, struct socket *parent) { }
void cgroup_sk_alloc(struct sock_cgroup_data *skcd) { }
void cgroup_sk_clone(struct sock_cgroup_data *skcd) { }
void cgroup_sk_free(struct sock_cgroup_data *skcd) { }
bool ns_capable(struct user_namespace *ns, int cap) { return true; }
int netlink_has_listeners(struct sock *sk, unsigned int group) { return 0; }
int sk_filter_trim_cap(struct sock *sk, struct sk_buff *skb, unsigned int cap) { return 0; }

// bit waits poll; wake_up_bit then has nothing to do
int out_of_line_wait_on_bit(void *word, int bit, wait_bit_action_f *action, unsigned mode)
{
	while (test_bit(bit, word))
		usleep_range(500, 1000);
	return 0;
}

int out_of_line_wait_on_bit_timeout(void *word, int bit, wait_bit_action_f *action,
				    unsigned mode, unsigned long timeout)
{
	unsigned long end = jiffies + timeout;

	while (test_bit(bit, word)) {
		if (time_after(jiffies, end))
			return -EAGAIN;
		usleep_range(500, 1000);
	}
	return 0;
}

void wake_up_bit(void *word, int bit) { }

// sk_alloc reads the caller's cgroup class and priority: give current an
// empty css set (the shim's current is one shared task).
void lx_btcore_init(void)
{
	static struct cgroup_cls_state cls;
	static struct css_set set;
	int i;

	for (i = 0; i < CGROUP_SUBSYS_COUNT; i++)
		set.subsys[i] = &cls.css;
	RCU_INIT_POINTER(current->cgroups, &set);
}

// mgmt and hci sockets record who opened them
char *__get_task_comm(char *to, size_t len, struct task_struct *tsk)
{
	strscpy(to, "btmgr", len);
	return to;
}

// only hidp's session loop waits this way; it rechecks its queues after every
// return, so a short sleep does
long wait_woken(struct wait_queue_entry *wq_entry, unsigned mode, long timeout)
{
	usleep_range(3000, 4000);
	return timeout;
}

void __wake_up_sync_key(struct wait_queue_head *wq_head, unsigned int mode, void *key)
{
	__wake_up(wq_head, mode, 1, key);
}

// l2cap's accept waits on the listening socket; the wait itself is only needed
// so the symbol exists, the accept path runs nonblocking here.
void add_wait_queue_exclusive(struct wait_queue_head *wq_head, struct wait_queue_entry *wq_entry)
{
	unsigned long flags;

	wq_entry->flags |= WQ_FLAG_EXCLUSIVE;
	spin_lock_irqsave(&wq_head->lock, flags);
	list_add_tail(&wq_entry->entry, &wq_head->head);
	spin_unlock_irqrestore(&wq_head->lock, flags);
}
