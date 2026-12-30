#pragma once
#include <linux/kernel.h>

#define MSG_DONTWAIT 0x40
#define ITER_SOURCE 1
#define ITER_DEST 0

struct kvec { void *iov_base; size_t iov_len; };
struct iov_iter { struct kvec *kvec; size_t count; };
struct msghdr { int msg_flags; struct iov_iter msg_iter; };
struct socket;
struct proto_ops {
	int (*sendmsg)(struct socket *, struct msghdr *, size_t);
	int (*recvmsg)(struct socket *, struct msghdr *, size_t, int);
	int (*release)(struct socket *);
};
struct socket { struct proto_ops *ops; void *priv; };

void iov_iter_kvec(struct iov_iter *, int, struct kvec *, unsigned long, size_t);
