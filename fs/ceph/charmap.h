/* SPDX-License-Identifier: GPL-2.0 */
/*
 * CephFS charmaps: directories with normalized or case-insensitive names
 */

#ifndef _CEPH_CHARMAP_H
#define _CEPH_CHARMAP_H

#include <linux/types.h>

struct ceph_mds_reply_dir_entry;
struct inode;

/*
 * What to do with the names in a directory.
 *
 * The MDS stores and compares names as they are.  In a directory with a
 * charmap, it is up to the clients to turn each name that a user gives into
 * the one that the MDS knows (the wire name).  All clients have to agree on
 * that, or a file created by one can't be found by another.
 */
enum ceph_charmap {
	CEPH_CHARMAP_NONE = 0,		/* no charmap: names are used as is */
	CEPH_CHARMAP_NFD,		/* normalized, case-sensitive */
	CEPH_CHARMAP_NFD_FOLD,		/* normalized, case-insensitive */
	CEPH_CHARMAP_UNSUPPORTED,	/* this client can't map the names */
};

struct unicode_map;

int ceph_parse_optmetadata(void **p, void *end, u8 *charmap);

struct unicode_map *ceph_charmap_load(void);
void ceph_charmap_unload(struct unicode_map *um);

int __ceph_charmap_map(const struct unicode_map *um, u8 charmap,
		       const char *name, int len, char *out);
bool __ceph_charmap_altname_ok(const char *altname, u32 len);

void __ceph_charmap_update(struct inode *inode, u8 charmap);

bool ceph_charmap_mapped(const struct inode *dir);
void ceph_charmap_expire_dentries(struct inode *dir);
int ceph_charmap_may_create(const struct inode *dir);
int ceph_charmap_name(struct inode *dir, char *name, int len);
void ceph_charmap_show_name(struct inode *dir, char **name, u32 *len,
			    char *altname, u32 altname_len);
bool ceph_charmap_entry_ok(struct inode *dir,
			   const struct ceph_mds_reply_dir_entry *rde);
int ceph_charmap_check_name(struct inode *dir, const char *name, int len);

#endif /* _CEPH_CHARMAP_H */
