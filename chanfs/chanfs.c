/*
 * chanfs: a remote filesystem over a file channel.
 *
 *   chanfs [options] MOUNTPOINT
 *
 * A read-only directory with one directory for each provider program
 * connected to chanfs's unix socket (-o socket=PATH, else MOUNTPOINT.sock),
 * under which is the provider's tree of files (include/chanfs_proto.h): a
 * program there - a video player that browses, plays and seeks - sees
 * ordinary files, whose bytes come over the provider's channel.
 *
 * Attributes and directory entries are kept for a while (-o timeout=SECS,
 * 2), and file contents in blocks (-o block=KIB, 256), read ahead while a
 * file is read in order (-o readahead=N blocks, 8), the least recently used
 * going first past a limit (-o cache=MIB, 256).
 *
 * The FUSE loop runs in one thread and never waits for a provider: a
 * request that needs one is kept, and answered by the thread that reads the
 * provider's socket when the provider has.
 *
 * Part of the user's libfuse fork (kev-cam/libfuse).
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define FUSE_USE_VERSION FUSE_MAKE_VERSION(3, 12)

#include <fuse_lowlevel.h>
#include "chanfs_proto.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* --- options ------------------------------------------------------------ */

struct chanfs_opts {
	char *socket;
	unsigned block_kib;
	unsigned readahead;
	unsigned cache_mib;
	unsigned timeout;
};

static struct chanfs_opts opts = { NULL, 256, 8, 256, 2 };

#define OPT(t, p) { t, offsetof(struct chanfs_opts, p), 1 }
static const struct fuse_opt chanfs_optspec[] = {
	OPT("socket=%s", socket),
	OPT("block=%u", block_kib),
	OPT("readahead=%u", readahead),
	OPT("cache=%u", cache_mib),
	OPT("timeout=%u", timeout),
	FUSE_OPT_END
};

/* --- the model ---------------------------------------------------------- */

enum { B_NONE, B_WAIT, B_READY };

struct block {
	int state;
	int err;                /* the provider's ERROR for it, while failing */
	size_t len;
	char *data;
	uint64_t used;          /* when last read: for the LRU */
};

struct conn {
	struct conn *next;
	int fd;
	int dead;
	pthread_mutex_t wlock;  /* one message at a time on the socket */
	char *name;             /* its directory; NULL until its HELLO */
	struct node *root;
};

struct dent {
	char *name;
	struct stat st;
};

struct node {
	struct node *hnext;     /* in its hash bucket */
	fuse_ino_t ino;
	struct conn *conn;      /* NULL: the mount's own root */
	char *path;             /* in the provider's tree */
	struct stat st;
	int have_attr;
	double attr_time;
	struct dent *ents;      /* a directory's entries, kept */
	size_t nents;
	double list_time;
	/* a file's blocks, for the size and mtime they were fetched at */
	struct block *blocks;
	uint64_t nblocks, bsize;
	int64_t bmtime;
	unsigned gen;           /* (blocks made again: older replies go) */
	uint64_t next_off;      /* where a read in order would go next */
	int opens;
	int kept_open;          /* the blocks are as at the last open */
};

/* a request waiting for a provider */
enum { OP_LOOKUP, OP_GETATTR, OP_OPEN, OP_READDIR, OP_BLOCK };

struct op {
	struct op *next;
	uint64_t req;
	int kind;
	fuse_req_t freq;
	struct node *node;      /* the parent, for OP_LOOKUP */
	char *name;             /* OP_LOOKUP: the child's */
	struct fuse_file_info fi;       /* OP_OPEN */
	size_t size;            /* OP_READDIR */
	off_t off;
	struct dent *ents;      /* OP_READDIR: what has come */
	size_t nents;
	uint64_t block;         /* OP_BLOCK */
	unsigned gen;
};

/* a read waiting for blocks */
struct pending {
	struct pending *next;
	fuse_req_t req;
	struct node *node;
	uint64_t off;
	size_t size;
};

/* a notification to the kernel, sent once the lock is let go */
struct notice {
	struct notice *next;
	fuse_ino_t parent, ino;
	char *name;
};

#define NBUCKETS 4096

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct node *buckets[NBUCKETS];
static struct node **by_ino;
static size_t by_ino_cap;
static fuse_ino_t next_ino = 2;
static struct node root_node = { .ino = FUSE_ROOT_ID };
static struct conn *conns;
static struct op *ops;
static struct pending *pendings;
static struct notice *notices;
static uint64_t next_req = 1;
static uint64_t clock_tick;
static uint64_t cached_bytes;
static struct fuse_session *session;
static size_t block_size;

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* --- the socket --------------------------------------------------------- */

static int send_msg(struct conn *c, uint32_t type, uint64_t req, uint64_t a,
		    uint64_t b, const void *payload, uint32_t plen)
{
	struct chanfs_msg m = { htole32(type), htole32(plen), 0, htole64(req),
				htole64(a), htole64(b) };
	int ok = 1;

	if (c->dead)
		return -1;
	pthread_mutex_lock(&c->wlock);
	const char *p = (const char *) &m;
	size_t left = sizeof(m);
	for (int part = 0; part < 2 && ok; part++) {
		while (left > 0) {
			ssize_t n = send(c->fd, p, left, MSG_NOSIGNAL);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0) {
				ok = 0;
				break;
			}
			p += n;
			left -= n;
		}
		p = payload;
		left = plen;
	}
	pthread_mutex_unlock(&c->wlock);
	return ok ? 0 : -1;
}

static int send_path(struct conn *c, uint32_t type, uint64_t req, uint64_t a,
		     uint64_t b, const char *path)
{
	return send_msg(c, type, req, a, b, path, strlen(path));
}

static int read_full(int fd, void *buf, size_t len)
{
	char *p = buf;
	while (len > 0) {
		ssize_t n = read(fd, p, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= n;
	}
	return 0;
}

/* --- nodes (lock held) --------------------------------------------------- */

static unsigned hash(struct conn *c, const char *path)
{
	uint64_t h = 1469598103934665603ULL ^ (uintptr_t) c;
	for (const unsigned char *p = (const unsigned char *) path; *p; p++)
		h = (h ^ *p) * 1099511628211ULL;
	return h % NBUCKETS;
}

static struct node *find_node(struct conn *c, const char *path)
{
	for (struct node *n = buckets[hash(c, path)]; n; n = n->hnext)
		if (n->conn == c && strcmp(n->path, path) == 0)
			return n;
	return NULL;
}

static struct node *node_by_ino(fuse_ino_t ino)
{
	if (ino == FUSE_ROOT_ID)
		return &root_node;
	return ino < by_ino_cap ? by_ino[ino] : NULL;
}

static struct node *make_node(struct conn *c, const char *path)
{
	struct node *n = find_node(c, path);
	if (n)
		return n;
	n = calloc(1, sizeof(*n));
	if (!n || !(n->path = strdup(path))) {
		free(n);
		return NULL;
	}
	if (next_ino >= by_ino_cap) {
		size_t cap = by_ino_cap ? by_ino_cap * 2 : 1024;
		struct node **p = realloc(by_ino, cap * sizeof(*p));
		if (!p) {
			free(n->path);
			free(n);
			return NULL;
		}
		memset(p + by_ino_cap, 0, (cap - by_ino_cap) * sizeof(*p));
		by_ino = p;
		by_ino_cap = cap;
	}
	n->conn = c;
	n->ino = next_ino++;
	by_ino[n->ino] = n;
	unsigned h = hash(c, path);
	n->hnext = buckets[h];
	buckets[h] = n;
	return n;
}

static char *child_path(struct node *parent, const char *name)
{
	size_t a = strlen(parent->path), b = strlen(name);
	char *p = malloc(a + b + 2);
	if (!p)
		return NULL;
	memcpy(p, parent->path, a);
	size_t at = a;
	if (a == 0 || parent->path[a - 1] != '/')
		p[at++] = '/';
	memcpy(p + at, name, b + 1);
	return p;
}

static void add_notice(fuse_ino_t parent, fuse_ino_t ino, const char *name)
{
	struct notice *n = calloc(1, sizeof(*n));
	if (!n)
		return;
	n->parent = parent;
	n->ino = ino;
	n->name = name ? strdup(name) : NULL;
	n->next = notices;
	notices = n;
}

/* send the notices kept (lock NOT held: the kernel may wait on a read
   that needs it) */
static void flush_notices(void)
{
	pthread_mutex_lock(&lock);
	struct notice *list = notices;
	notices = NULL;
	pthread_mutex_unlock(&lock);
	while (list) {
		struct notice *n = list;
		list = n->next;
		if (n->name)
			fuse_lowlevel_notify_inval_entry(session, n->parent, n->name,
							 strlen(n->name));
		if (n->ino)
			fuse_lowlevel_notify_inval_inode(session, n->ino, 0, 0);
		free(n->name);
		free(n);
	}
}

static void free_blocks(struct node *n)
{
	for (uint64_t k = 0; k < n->nblocks; k++)
		if (n->blocks[k].data) {
			cached_bytes -= n->blocks[k].len;
			free(n->blocks[k].data);
		}
	free(n->blocks);
	n->blocks = NULL;
	n->nblocks = 0;
	n->gen++;
}

static void free_ents(struct dent *e, size_t count)
{
	for (size_t i = 0; i < count; i++)
		free(e[i].name);
	free(e);
}

static void set_attr(struct node *n, const struct stat *st)
{
	n->st = *st;
	n->st.st_ino = n->ino;
	n->have_attr = 1;
	n->attr_time = now();
	/* a file that changed: its blocks go */
	if (S_ISREG(st->st_mode) && n->blocks &&
	    ((uint64_t) st->st_size != n->bsize || (int64_t) st->st_mtime != n->bmtime)) {
		free_blocks(n);
		n->kept_open = 0;
	}
}

static int fresh(double t)
{
	return now() - t < opts.timeout;
}

/* (a's fields little-endian, as they came) */
static void attr_to_stat(const struct chanfs_attr *wire, struct stat *st)
{
	struct chanfs_attr x = {
		le32toh(wire->mode), le32toh(wire->nlink),
		le64toh(wire->size), (int64_t) le64toh((uint64_t) wire->mtime)
	};
	const struct chanfs_attr *a = &x;

	memset(st, 0, sizeof(*st));
	st->st_mode = a->mode & ~(S_IWUSR | S_IWGRP | S_IWOTH);   /* read-only */
	st->st_nlink = a->nlink ? a->nlink : 1;
	st->st_size = a->size;
	st->st_mtime = st->st_atime = st->st_ctime = a->mtime;
	st->st_uid = getuid();
	st->st_gid = getgid();
	st->st_blksize = block_size;
	st->st_blocks = (a->size + 511) / 512;
}

static struct op *new_op(int kind, fuse_req_t freq, struct node *node)
{
	struct op *o = calloc(1, sizeof(*o));
	if (!o)
		return NULL;
	o->req = next_req++;
	o->kind = kind;
	o->freq = freq;
	o->node = node;
	o->next = ops;
	ops = o;
	return o;
}

static struct op *take_op(uint64_t req)
{
	for (struct op **pp = &ops; *pp; pp = &(*pp)->next)
		if ((*pp)->req == req) {
			struct op *o = *pp;
			*pp = o->next;
			return o;
		}
	return NULL;
}

static void free_op(struct op *o)
{
	free(o->name);
	free_ents(o->ents, o->nents);
	free(o);
}

/* --- blocks (lock held) -------------------------------------------------- */

static int ensure_blocks(struct node *n)
{
	if (n->blocks)
		return 0;
	n->bsize = n->st.st_size;
	n->bmtime = n->st.st_mtime;
	n->nblocks = (n->bsize + block_size - 1) / block_size;
	n->blocks = calloc(n->nblocks ? n->nblocks : 1, sizeof(struct block));
	return n->blocks ? 0 : -1;
}

static void want_block(struct node *n, uint64_t k)
{
	if (k >= n->nblocks || n->conn->dead)
		return;
	struct block *b = &n->blocks[k];
	if (b->state != B_NONE)
		return;
	struct op *o = new_op(OP_BLOCK, NULL, n);
	if (!o)
		return;
	o->block = k;
	o->gen = n->gen;
	uint64_t off = k * block_size;
	uint64_t len = n->bsize - off < block_size ? n->bsize - off : block_size;
	b->state = B_WAIT;
	b->err = 0;
	if (send_path(n->conn, CHANFS_READ, o->req, off, len, n->path) < 0) {
		b->state = B_NONE;
		free_op(take_op(o->req));
	}
}

/* whether a read's bytes are all here; if not, asks for those missing;
   *err when one of them failed */
static int read_ready(struct node *n, uint64_t off, size_t size, int *err)
{
	*err = 0;
	if (size == 0)
		return 1;
	uint64_t k0 = off / block_size, k1 = (off + size - 1) / block_size;
	int ready = 1;
	for (uint64_t k = k0; k <= k1 && k < n->nblocks; k++) {
		struct block *b = &n->blocks[k];
		if (b->err) {
			*err = b->err;
			return 0;
		}
		if (b->state != B_READY) {
			ready = 0;
			want_block(n, k);
		}
	}
	return ready;
}

static void reply_read(fuse_req_t req, struct node *n, uint64_t off, size_t size)
{
	char *buf = malloc(size ? size : 1);
	size_t got = 0;
	if (!buf) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	while (got < size) {
		uint64_t k = (off + got) / block_size;
		if (k >= n->nblocks)
			break;
		struct block *b = &n->blocks[k];
		size_t in = (off + got) - k * block_size;
		if (in >= b->len)
			break;                  /* short: the end of the file */
		size_t c = b->len - in < size - got ? b->len - in : size - got;
		memcpy(buf + got, b->data + in, c);
		b->used = ++clock_tick;
		got += c;
	}
	fuse_reply_buf(req, buf, got);
	free(buf);
}

static int block_needed(struct node *n, uint64_t k)
{
	for (struct pending *p = pendings; p; p = p->next)
		if (p->node == n && p->size && k >= p->off / block_size &&
		    k <= (p->off + p->size - 1) / block_size)
			return 1;
	return 0;
}

/* the least recently used blocks go while over the limit; not those a
   waiting read needs */
static void trim_cache(void)
{
	uint64_t limit = (uint64_t) opts.cache_mib << 20;
	while (cached_bytes > limit) {
		struct block *oldest = NULL;
		for (fuse_ino_t i = 2; i < next_ino; i++) {
			struct node *n = by_ino[i];
			for (uint64_t k = 0; n && k < n->nblocks; k++) {
				struct block *b = &n->blocks[k];
				if (b->state == B_READY && (!oldest || b->used < oldest->used)
				    && !block_needed(n, k))
					oldest = b;
			}
		}
		if (!oldest)
			break;
		cached_bytes -= oldest->len;
		free(oldest->data);
		oldest->data = NULL;
		oldest->len = 0;
		oldest->state = B_NONE;
	}
}

static void serve_pendings(struct node *n)
{
	struct pending **pp = &pendings;
	while (*pp) {
		struct pending *p = *pp;
		int err = 0;
		if (p->node != n) {
			pp = &p->next;
			continue;
		}
		if (n->conn->dead) {
			fuse_reply_err(p->req, EIO);
		} else if (!n->blocks) {        /* (the file changed under it) */
			if (ensure_blocks(n) == 0 && read_ready(n, p->off, p->size, &err))
				reply_read(p->req, n, p->off, p->size);
			else if (err)
				fuse_reply_err(p->req, err);
			else {
				pp = &p->next;
				continue;
			}
		} else if (read_ready(n, p->off, p->size, &err)) {
			reply_read(p->req, n, p->off, p->size);
		} else if (err) {
			fuse_reply_err(p->req, err);
		} else {
			pp = &p->next;
			continue;
		}
		*pp = p->next;
		free(p);
	}
}

/* --- answers to requests (lock held) ------------------------------------ */

static void reply_entry(fuse_req_t req, struct node *n)
{
	struct fuse_entry_param e;
	memset(&e, 0, sizeof(e));
	e.ino = n->ino;
	e.attr = n->st;
	e.attr_timeout = opts.timeout;
	e.entry_timeout = opts.timeout;
	fuse_reply_entry(req, &e);
}

static void do_open(fuse_req_t req, struct node *n, struct fuse_file_info *fi)
{
	if (S_ISDIR(n->st.st_mode)) {
		fuse_reply_err(req, EISDIR);
		return;
	}
	if (!S_ISREG(n->st.st_mode)) {
		fuse_reply_err(req, EACCES);
		return;
	}
	n->opens++;
	fi->keep_cache = n->blocks && n->kept_open;
	n->kept_open = 1;
	fuse_reply_open(req, fi);
	send_path(n->conn, CHANFS_OPEN, 0, 0, 0, n->path);
}

static void reply_dir(fuse_req_t req, struct node *dir, size_t size, off_t off)
{
	char *buf = calloc(1, size ? size : 1);
	size_t used = 0;
	struct stat st;
	off_t i = 0;
	if (!buf) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	for (;; i++) {
		const char *name;
		memset(&st, 0, sizeof(st));
		if (i == 0 || i == 1) {
			name = i == 0 ? "." : "..";
			st.st_ino = dir->ino;
			st.st_mode = S_IFDIR;
		} else if (dir == &root_node) {
			struct conn *c = conns;
			off_t k = i - 2;
			for (; c; c = c->next)
				if (c->name && !c->dead && k-- == 0)
					break;
			if (!c)
				break;
			name = c->name;
			st.st_ino = c->root ? c->root->ino : 0;
			st.st_mode = S_IFDIR;
		} else {
			if ((size_t) (i - 2) >= dir->nents)
				break;
			struct dent *e = &dir->ents[i - 2];
			name = e->name;
			st.st_mode = e->st.st_mode;
		}
		if (i < off)
			continue;
		size_t need = fuse_add_direntry(req, NULL, 0, name, NULL, 0);
		if (used + need > size)
			break;
		fuse_add_direntry(req, buf + used, size - used, name, &st, i + 1);
		used += need;
	}
	fuse_reply_buf(req, buf, used);
	free(buf);
}

/* the entries a directory listing brought: kept, and each a node with its
   attributes (a player that browses looks at all of them) */
static void keep_listing(struct node *dir, struct dent *ents, size_t count)
{
	free_ents(dir->ents, dir->nents);
	dir->ents = ents;
	dir->nents = count;
	dir->list_time = now();
	for (size_t i = 0; i < count; i++) {
		char *p = child_path(dir, ents[i].name);
		struct node *n = p ? make_node(dir->conn, p) : NULL;
		free(p);
		if (n)
			set_attr(n, &ents[i].st);
	}
}

/* --- a provider's messages ---------------------------------------------- */

static void fail_conn_ops(struct conn *c)
{
	for (struct op **pp = &ops; *pp;) {
		struct op *o = *pp;
		if (o->node && o->node->conn == c) {
			*pp = o->next;
			if (o->kind == OP_BLOCK) {
				if (o->gen == o->node->gen && o->block < o->node->nblocks)
					o->node->blocks[o->block].state = B_NONE;
			} else {
				fuse_reply_err(o->freq, EIO);
			}
			free_op(o);
		} else {
			pp = &o->next;
		}
	}
	for (fuse_ino_t i = 2; i < next_ino; i++)
		if (by_ino[i] && by_ino[i]->conn == c)
			serve_pendings(by_ino[i]);      /* (all fail: EIO) */
}

static void on_hello(struct conn *c, char *payload, size_t len)
{
	if (c->name || len == 0 || memchr(payload, '/', len))
		return;
	char name[256];
	snprintf(name, sizeof(name), "%.200s", payload);
	/* a name taken: NAME-2, NAME-3, ... */
	for (int k = 2; ; k++) {
		int taken = 0;
		for (struct conn *o = conns; o && !taken; o = o->next)
			taken = o != c && o->name && !o->dead && strcmp(o->name, name) == 0;
		if (!taken)
			break;
		snprintf(name, sizeof(name), "%.200s-%d", payload, k);
	}
	c->name = strdup(name);
	if (c->name)
		send_msg(c, CHANFS_NAME, 0, 0, 0, c->name, strlen(c->name));
	c->root = make_node(c, "/");
	if (c->root) {
		struct stat st;
		memset(&st, 0, sizeof(st));
		st.st_mode = S_IFDIR | 0555;
		st.st_nlink = 2;
		st.st_uid = getuid();
		st.st_gid = getgid();
		st.st_mtime = time(NULL);
		set_attr(c->root, &st);
		c->root->attr_time = 0;         /* (the provider's own, when asked) */
	}
	add_notice(FUSE_ROOT_ID, 0, name);      /* (a "no such" the kernel kept) */
}

static void on_attr(struct op *o, char *payload, size_t len)
{
	struct stat st;
	if (len < sizeof(struct chanfs_attr)) {
		if (o->freq)
			fuse_reply_err(o->freq, EIO);
		return;
	}
	attr_to_stat((const struct chanfs_attr *) payload, &st);
	if (o->kind == OP_LOOKUP) {
		char *p = child_path(o->node, o->name);
		struct node *n = p ? make_node(o->node->conn, p) : NULL;
		free(p);
		if (!n) {
			fuse_reply_err(o->freq, ENOMEM);
			return;
		}
		set_attr(n, &st);
		reply_entry(o->freq, n);
	} else if (o->kind == OP_GETATTR) {
		set_attr(o->node, &st);
		fuse_reply_attr(o->freq, &o->node->st, opts.timeout);
	} else if (o->kind == OP_OPEN) {
		set_attr(o->node, &st);
		do_open(o->freq, o->node, &o->fi);
	}
}

static void on_dirents(struct conn *c, struct chanfs_msg *m, char *payload)
{
	struct op *o = NULL;
	for (struct op *x = ops; x; x = x->next)
		if (x->req == m->req)
			o = x;
	if (!o || o->kind != OP_READDIR)
		return;
	size_t at = 0;
	while (at + sizeof(struct chanfs_attr) + 2 <= m->plen) {
		struct chanfs_attr a;
		uint16_t nl;
		memcpy(&a, payload + at, sizeof(a));
		memcpy(&nl, payload + at + sizeof(a), 2);
		nl = le16toh(nl);
		at += sizeof(a) + 2;
		if (at + nl > m->plen)
			break;
		char *name = strndup(payload + at, nl);
		at += nl;
		if (!name)
			break;
		if (!nl || memchr(name, '/', nl) || strlen(name) != nl ||
		    !strcmp(name, ".") || !strcmp(name, "..")) {
			free(name);
			continue;
		}
		struct dent *e = realloc(o->ents, (o->nents + 1) * sizeof(*e));
		if (!e) {
			free(name);
			break;
		}
		o->ents = e;
		e[o->nents].name = name;
		attr_to_stat(&a, &e[o->nents].st);
		o->nents++;
	}
	if (m->b)
		return;                         /* more to come */
	take_op(o->req);
	keep_listing(o->node, o->ents, o->nents);
	o->ents = NULL;
	o->nents = 0;
	reply_dir(o->freq, o->node, o->size, o->off);
	free_op(o);
	(void) c;
}

static void on_data(struct op *o, struct chanfs_msg *m, char *payload)
{
	struct node *n = o->node;
	if (o->gen != n->gen || o->block >= n->nblocks) {
		free(payload);                  /* (for blocks made again since) */
		return;
	}
	struct block *b = &n->blocks[o->block];
	if (b->state == B_WAIT) {
		if (m->type == CHANFS_DATA) {
			b->data = payload;
			payload = NULL;
			b->len = m->plen;
			b->state = B_READY;
			b->used = ++clock_tick;
			cached_bytes += b->len;
		} else {
			b->state = B_NONE;
			b->err = m->a ? (int) m->a : EIO;
		}
		serve_pendings(n);
		b->err = 0;                     /* later reads ask again */
		trim_cache();
	}
	free(payload);
}

static void on_inval(struct conn *c, const char *path)
{
	struct node *n = find_node(c, path);
	if (!n)
		return;
	n->have_attr = 0;
	n->attr_time = 0;
	n->list_time = 0;
	if (n->blocks && !block_needed(n, 0))
		free_blocks(n);
	n->kept_open = 0;
	add_notice(0, n->ino, NULL);
	/* its entry in its directory, and that directory's listing */
	const char *slash = strrchr(path, '/');
	if (slash && slash[1]) {
		char *dir = strndup(path, slash == path ? 1 : (size_t) (slash - path));
		struct node *d = dir ? find_node(c, dir) : NULL;
		free(dir);
		if (d) {
			d->list_time = 0;
			add_notice(d->ino, 0, slash + 1);
		}
	}
}

static void on_message(struct conn *c, struct chanfs_msg *m, char *payload)
{
	pthread_mutex_lock(&lock);
	switch (m->type) {
	case CHANFS_HELLO:
		on_hello(c, payload, m->plen);
		break;
	case CHANFS_DIRENTS:
		on_dirents(c, m, payload);
		break;
	case CHANFS_INVAL:
		on_inval(c, payload);
		break;
	case CHANFS_ATTR:
	case CHANFS_DATA:
	case CHANFS_ERROR: {
		struct op *o = take_op(m->req);
		if (!o || !o->node || o->node->conn != c) {
			if (o)
				free_op(o);
			break;
		}
		if (o->kind == OP_BLOCK) {
			if (m->type != CHANFS_ATTR) {
				on_data(o, m, payload);
				payload = NULL;
			}
		} else if (m->type == CHANFS_ERROR) {
			fuse_reply_err(o->freq, m->a ? (int) m->a : EIO);
		} else if (m->type == CHANFS_ATTR) {
			on_attr(o, payload, m->plen);
		} else {
			fuse_reply_err(o->freq, EIO);
		}
		free_op(o);
		break;
	}
	}
	pthread_mutex_unlock(&lock);
	free(payload);
	flush_notices();
}

static void drop_conn(struct conn *c)
{
	pthread_mutex_lock(&lock);
	c->dead = 1;
	fail_conn_ops(c);
	if (c->name)
		add_notice(FUSE_ROOT_ID, 0, c->name);
	pthread_mutex_unlock(&lock);
	flush_notices();
}

static void *conn_thread(void *arg)
{
	struct conn *c = arg;
	struct chanfs_msg m;
	char me[] = "chanfs";
	send_msg(c, CHANFS_HELLO, 0, CHANFS_PROTO_VERSION, 0, me, sizeof(me) - 1);
	while (read_full(c->fd, &m, sizeof(m)) == 0) {
		m.type = le32toh(m.type);
		m.plen = le32toh(m.plen);
		m.req = le64toh(m.req);
		m.a = le64toh(m.a);
		m.b = le64toh(m.b);
		if (m.plen > CHANFS_MAX_PAYLOAD)
			break;
		char *payload = malloc(m.plen + 1);
		if (!payload || read_full(c->fd, payload, m.plen) < 0) {
			free(payload);
			break;
		}
		payload[m.plen] = 0;
		on_message(c, &m, payload);
	}
	drop_conn(c);
	/* (the conn stays: nodes and open files still point at it) */
	shutdown(c->fd, SHUT_RDWR);
	return NULL;
}

static int listen_fd = -1;

static void *accept_thread(void *arg)
{
	(void) arg;
	for (;;) {
		int fd = accept(listen_fd, NULL, NULL);
		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			break;
		}
		struct conn *c = calloc(1, sizeof(*c));
		if (!c) {
			close(fd);
			continue;
		}
		c->fd = fd;
		pthread_mutex_init(&c->wlock, NULL);
		pthread_mutex_lock(&lock);
		c->next = conns;
		conns = c;
		pthread_mutex_unlock(&lock);
		pthread_t t;
		if (pthread_create(&t, NULL, conn_thread, c) == 0)
			pthread_detach(t);
		else
			drop_conn(c);
	}
	return NULL;
}

/* --- the filesystem ------------------------------------------------------ */

static void root_attr(struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_ino = FUSE_ROOT_ID;
	st->st_mode = S_IFDIR | 0555;
	st->st_nlink = 2;
	st->st_uid = getuid();
	st->st_gid = getgid();
	st->st_mtime = time(NULL);
}

/* the node of an inode whose provider is still there; else replies */
static struct node *live(fuse_req_t req, fuse_ino_t ino)
{
	struct node *n = node_by_ino(ino);
	if (!n) {
		fuse_reply_err(req, ENOENT);
		return NULL;
	}
	if (n != &root_node && n->conn->dead) {
		fuse_reply_err(req, EIO);
		return NULL;
	}
	return n;
}

static void cfs_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	pthread_mutex_lock(&lock);
	struct node *p = live(req, parent);
	if (!p)
		goto out;
	if (p == &root_node) {
		struct conn *c = conns;
		for (; c; c = c->next)
			if (c->name && !c->dead && strcmp(c->name, name) == 0)
				break;
		if (!c || !c->root) {
			fuse_reply_err(req, ENOENT);
			goto out;
		}
		reply_entry(req, c->root);
		goto out;
	}
	char *path = child_path(p, name);
	struct node *n = path ? find_node(p->conn, path) : NULL;
	free(path);
	if (n && n->have_attr && fresh(n->attr_time)) {
		reply_entry(req, n);
		goto out;
	}
	/* in a directory listed a moment ago and not there: no such */
	if (fresh(p->list_time) && p->ents && !n) {
		fuse_reply_err(req, ENOENT);
		goto out;
	}
	struct op *o = new_op(OP_LOOKUP, req, p);
	char *cp = child_path(p, name);
	if (!o || !cp || !(o->name = strdup(name))) {
		free(cp);
		if (o)
			free_op(take_op(o->req));
		fuse_reply_err(req, ENOMEM);
		goto out;
	}
	if (send_path(p->conn, CHANFS_STAT, o->req, 0, 0, cp) < 0) {
		free_op(take_op(o->req));
		fuse_reply_err(req, EIO);
	}
	free(cp);
out:
	pthread_mutex_unlock(&lock);
}

static void cfs_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	(void) fi;
	pthread_mutex_lock(&lock);
	struct node *n = live(req, ino);
	if (!n)
		goto out;
	if (n == &root_node) {
		struct stat st;
		root_attr(&st);
		fuse_reply_attr(req, &st, opts.timeout);
	} else if (n->have_attr && fresh(n->attr_time)) {
		fuse_reply_attr(req, &n->st, opts.timeout);
	} else {
		struct op *o = new_op(OP_GETATTR, req, n);
		if (!o)
			fuse_reply_err(req, ENOMEM);
		else if (send_path(n->conn, CHANFS_STAT, o->req, 0, 0, n->path) < 0) {
			free_op(take_op(o->req));
			fuse_reply_err(req, EIO);
		}
	}
out:
	pthread_mutex_unlock(&lock);
}

static void cfs_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
			struct fuse_file_info *fi)
{
	(void) fi;
	pthread_mutex_lock(&lock);
	struct node *n = live(req, ino);
	if (!n)
		goto out;
	if (n != &root_node && !S_ISDIR(n->st.st_mode) && n->have_attr) {
		fuse_reply_err(req, ENOTDIR);
		goto out;
	}
	/* the listing kept, unless it is old when the reading starts again */
	if (n == &root_node || (n->ents && (off > 0 || fresh(n->list_time))) ||
	    (off > 0 && n->list_time > 0)) {
		reply_dir(req, n, size, off);
		goto out;
	}
	struct op *o = new_op(OP_READDIR, req, n);
	if (!o) {
		fuse_reply_err(req, ENOMEM);
		goto out;
	}
	o->size = size;
	o->off = off;
	if (send_path(n->conn, CHANFS_READDIR, o->req, 0, 0, n->path) < 0) {
		free_op(take_op(o->req));
		fuse_reply_err(req, EIO);
	}
out:
	pthread_mutex_unlock(&lock);
}

static void cfs_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	if ((fi->flags & O_ACCMODE) != O_RDONLY) {
		fuse_reply_err(req, EROFS);
		return;
	}
	pthread_mutex_lock(&lock);
	struct node *n = live(req, ino);
	if (!n)
		goto out;
	if (n == &root_node) {
		fuse_reply_err(req, EISDIR);
	} else if (n->have_attr && fresh(n->attr_time)) {
		do_open(req, n, fi);
	} else {        /* (whether it changed since: its blocks, if so, go) */
		struct op *o = new_op(OP_OPEN, req, n);
		if (!o) {
			fuse_reply_err(req, ENOMEM);
		} else {
			o->fi = *fi;
			if (send_path(n->conn, CHANFS_STAT, o->req, 0, 0, n->path) < 0) {
				free_op(take_op(o->req));
				fuse_reply_err(req, EIO);
			}
		}
	}
out:
	pthread_mutex_unlock(&lock);
}

static void cfs_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	(void) fi;
	pthread_mutex_lock(&lock);
	struct node *n = node_by_ino(ino);
	if (n && n != &root_node && n->opens > 0 && --n->opens == 0)
		send_path(n->conn, CHANFS_CLOSE, 0, 0, 0, n->path);
	pthread_mutex_unlock(&lock);
	fuse_reply_err(req, 0);
}

static void cfs_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
		     struct fuse_file_info *fi)
{
	(void) fi;
	pthread_mutex_lock(&lock);
	struct node *n = live(req, ino);
	if (!n)
		goto out;
	if (n == &root_node || ensure_blocks(n) < 0) {
		fuse_reply_err(req, n == &root_node ? EISDIR : ENOMEM);
		goto out;
	}
	if ((uint64_t) off >= n->bsize)
		size = 0;
	else if (off + size > n->bsize)
		size = n->bsize - off;
	if ((uint64_t) off == n->next_off && size) {    /* in order: ahead */
		uint64_t k = (off + size - 1) / block_size;
		for (unsigned i = 1; i <= opts.readahead; i++)
			want_block(n, k + i);
	}
	n->next_off = off + size;
	int err;
	if (read_ready(n, off, size, &err)) {
		reply_read(req, n, off, size);
	} else if (err) {
		fuse_reply_err(req, err);
	} else {
		struct pending *p = calloc(1, sizeof(*p));
		if (!p) {
			fuse_reply_err(req, ENOMEM);
		} else {
			p->req = req;
			p->node = n;
			p->off = off;
			p->size = size;
			p->next = pendings;
			pendings = p;
		}
	}
out:
	pthread_mutex_unlock(&lock);
}

static const struct fuse_lowlevel_ops cfs_ops = {
	.lookup  = cfs_lookup,
	.getattr = cfs_getattr,
	.readdir = cfs_readdir,
	.open    = cfs_open,
	.release = cfs_release,
	.read    = cfs_read,
};

/* --- main ---------------------------------------------------------------- */

static void usage(const char *prog)
{
	printf("usage: %s [options] MOUNTPOINT\n\n"
	       "A remote filesystem over a file channel: a directory for each\n"
	       "provider program connected to a unix socket, holding its tree,\n"
	       "whose bytes it sends on demand (include/chanfs_proto.h).\n\n"
	       "    -o socket=PATH      the providers' socket (MOUNTPOINT.sock)\n"
	       "    -o timeout=SECS     attributes and entries kept (2)\n"
	       "    -o block=KIB        bytes fetched at a time (256)\n"
	       "    -o readahead=N      blocks fetched ahead of a read in order (8)\n"
	       "    -o cache=MIB        blocks kept, at most (256)\n\n", prog);
	fuse_cmdline_help();
	fuse_lowlevel_help();
}

int main(int argc, char *argv[])
{
	struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
	struct fuse_cmdline_opts copts;
	char sockpath[sizeof(((struct sockaddr_un *) 0)->sun_path)] = "";
	int ret = 1;

	memset(&copts, 0, sizeof(copts));
	if (fuse_opt_parse(&args, &opts, chanfs_optspec, NULL) == -1)
		return 1;
	if (fuse_parse_cmdline(&args, &copts) != 0)
		return 1;
	if (copts.show_help) {
		usage(argv[0]);
		ret = 0;
		goto out_args;
	}
	if (copts.show_version) {
		printf("chanfs (protocol %d), FUSE library version %s\n",
		       CHANFS_PROTO_VERSION, fuse_pkgversion());
		ret = 0;
		goto out_args;
	}
	if (!copts.mountpoint) {
		fprintf(stderr, "usage: %s [options] MOUNTPOINT (--help for more)\n", argv[0]);
		goto out_args;
	}
	if (opts.block_kib < 4 || opts.block_kib > (CHANFS_MAX_PAYLOAD >> 10)) {
		fprintf(stderr, "chanfs: block=%u: between 4 and %u KiB\n",
			opts.block_kib, CHANFS_MAX_PAYLOAD >> 10);
		goto out_args;
	}
	block_size = (size_t) opts.block_kib << 10;
	signal(SIGPIPE, SIG_IGN);

	/* the providers' socket, made (its owner's alone) before the mount, so
	   that both are there when a daemonized chanfs returns */
	if (opts.socket)
		snprintf(sockpath, sizeof(sockpath), "%s", opts.socket);
	else if (snprintf(sockpath, sizeof(sockpath), "%s.sock", copts.mountpoint)
		 >= (int) sizeof(sockpath)) {
		fprintf(stderr, "chanfs: %s.sock: too long a path for a socket "
			"(-o socket=PATH)\n", copts.mountpoint);
		sockpath[0] = 0;
		goto out_args;
	}
	listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockpath);
	unlink(sockpath);
	mode_t old = umask(077);
	if (listen_fd < 0 || bind(listen_fd, (struct sockaddr *) &addr, sizeof(addr)) < 0
	    || listen(listen_fd, 8) < 0) {
		umask(old);
		fprintf(stderr, "chanfs: socket %s: %s\n", sockpath, strerror(errno));
		goto out_sock;
	}
	umask(old);

	session = fuse_session_new(&args, &cfs_ops, sizeof(cfs_ops), NULL);
	if (!session)
		goto out_sock;
	if (fuse_set_signal_handlers(session) != 0)
		goto out_session;
	if (fuse_session_mount(session, copts.mountpoint) != 0)
		goto out_signals;
	fuse_daemonize(copts.foreground);

	/* (threads after the fork that daemonizing makes) */
	pthread_t t;
	if (pthread_create(&t, NULL, accept_thread, NULL) != 0) {
		fprintf(stderr, "chanfs: no thread for the socket\n");
		goto out_unmount;
	}
	pthread_detach(t);

	ret = fuse_session_loop(session);

out_unmount:
	fuse_session_unmount(session);
out_signals:
	fuse_remove_signal_handlers(session);
out_session:
	fuse_session_destroy(session);
out_sock:
	if (listen_fd >= 0)
		close(listen_fd);
	if (sockpath[0])
		unlink(sockpath);
out_args:
	free(copts.mountpoint);
	fuse_opt_free_args(&args);
	return ret ? 1 : 0;
}
