#ifndef FUSE_SOCKET_H
#define FUSE_SOCKET_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct fuse;
/* the path of inode nodeid under the mount point, in buf (lib/fuse.c); f
   NULL: the last struct fuse made.  0, or 1 if cut short, 2 if unknown */
int get_node_path(struct fuse *f, fuse_ino_t nodeid, char *buf, int size);

int fuse_socket_init(void);
void fuse_report_socket(int flags);
void fuse_socket_notify(const char *change, pid_t pid, const char *path);
void fuse_socket_notify_ino(const char *change, pid_t pid, const fuse_ino_t nodeid);
void fuse_socket_cleanup(void);
int fuse_socket_isfile(const char *name);
int fuse_socket_read(char *buf, size_t size, off_t offset);
const char *fuse_socket_getname(void);

extern struct fuse_dirent socket_file[];

#ifdef __cplusplus
}
#endif

#endif
