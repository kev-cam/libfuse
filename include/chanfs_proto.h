/*
 * chanfs: a remote filesystem over a file channel.  The provider protocol.
 *
 * chanfs mounts a read-only directory holding one directory for each
 * provider program connected to its unix socket.  Under it is the
 * provider's filesystem as the provider sees it (another machine's, at the
 * far end of the provider's own connection): chanfs asks the provider for
 * the attributes of paths, the entries of directories and byte ranges of
 * files, keeps what comes back (attributes and directories briefly, file
 * contents in blocks, read ahead), and so serves programs there - a video
 * player that browses, plays and seeks - an ordinary tree of files.
 *
 * Each message is a struct chanfs_msg, then plen bytes of payload.  Every
 * number, in the header and in payloads, is little-endian: a provider may
 * be on another machine, at the far end of a bridge.  Paths are absolute in the
 * provider's tree ("/" its root), with no NUL.
 *
 *   HELLO    both ways, first: a = CHANFS_PROTO_VERSION; from the provider,
 *            payload = its name (the directory it gets: no '/')
 *   STAT     chanfs: req; payload = a path
 *   ATTR     provider, to STAT: req; payload = struct chanfs_attr
 *   READDIR  chanfs: req; payload = a directory's path
 *   DIRENTS  provider, to READDIR: req, b = 1 when more DIRENTS follow;
 *            payload = entries, each a struct chanfs_attr, a uint16_t name
 *            length, the name (no '/', not "." or "..")
 *   READ     chanfs: req, a = offset, b = length; payload = a file's path
 *   DATA     provider, to READ: req; payload = the bytes (fewer than asked
 *            only at the end of the file)
 *   ERROR    provider, to STAT, READDIR or READ: req, a = an errno
 *   OPEN     chanfs: payload = a path someone has opened (no reply)
 *   CLOSE    chanfs: payload = a path the last who had it open has closed
 *   INVAL    provider: payload = a path whose attributes, entries or
 *            contents have changed: what chanfs kept of it goes
 *   NAME     chanfs, to the provider's HELLO: payload = the name of the
 *            directory it got (its own, or NAME-2, NAME-3... when that was
 *            taken); a bridge between the two learns where its tree is
 *
 * A side ignores a message of a type it does not know.
 *
 * A request still waiting when its provider disconnects fails with EIO, and
 * the provider's directory goes.
 *
 * This file is part of the user's libfuse fork (kev-cam/libfuse).
 * SPDX-License-Identifier: LGPL-2.1-only
 */

#ifndef CHANFS_PROTO_H
#define CHANFS_PROTO_H

#include <stdint.h>

#define CHANFS_PROTO_VERSION 1
#define CHANFS_MAX_PAYLOAD   (4u << 20)     /* bytes in one message */

enum chanfs_type {
	CHANFS_HELLO   = 1,
	CHANFS_STAT    = 2,
	CHANFS_ATTR    = 3,
	CHANFS_READDIR = 4,
	CHANFS_DIRENTS = 5,
	CHANFS_READ    = 6,
	CHANFS_DATA    = 7,
	CHANFS_ERROR   = 8,
	CHANFS_OPEN    = 9,
	CHANFS_CLOSE   = 10,
	CHANFS_INVAL   = 11,
	CHANFS_NAME    = 12,
};

struct chanfs_msg {
	uint32_t type;
	uint32_t plen;          /* bytes of payload after this */
	uint64_t id;            /* (unused: 0) */
	uint64_t req;
	uint64_t a;
	uint64_t b;
};

struct chanfs_attr {
	uint32_t mode;          /* as st_mode: type and permissions */
	uint32_t nlink;
	uint64_t size;
	int64_t mtime;          /* seconds */
};

#endif
