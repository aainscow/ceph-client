// SPDX-License-Identifier: GPL-2.0
/*
 * CephFS charmaps: directories with normalized or case-insensitive names
 *
 * The userspace clients do this in Client::_wrap_name() and
 * Client::_unwrap_name().
 */
#include <linux/ceph/ceph_debug.h>

#include <linux/ceph/decode.h>
#include <linux/unicode.h>
#include <kunit/visibility.h>

#include "super.h"
#include "mds_client.h"

/* The kinds of optional metadata an MDS can send with an inode. */
#define CEPH_OPTMETADATA_CHARMAP	1

static bool charmap_str_is(const void *str, u32 len, const char *want)
{
	return len == strlen(want) && !memcmp(str, want, len);
}

static int parse_charmap(void **p, void *end, u8 struct_compat, u8 *charmap)
{
	const void *form, *encoding;
	u32 form_len, encoding_len;
	u8 casesensitive;

	if (struct_compat > 1) {
		*charmap = CEPH_CHARMAP_UNSUPPORTED;
		return 0;
	}

	ceph_decode_8_safe(p, end, casesensitive, bad);
	ceph_decode_32_safe(p, end, form_len, bad);
	ceph_decode_need(p, end, form_len, bad);
	form = *p;
	*p += form_len;
	ceph_decode_32_safe(p, end, encoding_len, bad);
	ceph_decode_need(p, end, encoding_len, bad);
	encoding = *p;
	*p += encoding_len;

	/*
	 * The kernel has no tables for the other normalization forms.  Never
	 * use a similar mapping instead: files would get lost or duplicated.
	 */
	if (!charmap_str_is(encoding, encoding_len, "utf8") ||
	    !charmap_str_is(form, form_len, "nfd"))
		*charmap = CEPH_CHARMAP_UNSUPPORTED;
	else if (casesensitive)
		*charmap = CEPH_CHARMAP_NFD;
	else
		*charmap = CEPH_CHARMAP_NFD_FOLD;
	return 0;
bad:
	return -EIO;
}

/*
 * Parse the optional metadata of an inode.  Only the charmap is of interest.
 */
int ceph_parse_optmetadata(void **p, void *end, u8 *charmap)
{
	u8 struct_v, struct_compat;
	u32 len, num;

	*charmap = CEPH_CHARMAP_NONE;

	ceph_decode_8_safe(p, end, struct_v, bad);
	ceph_decode_8_safe(p, end, struct_compat, bad);
	ceph_decode_32_safe(p, end, len, bad);
	ceph_decode_need(p, end, len, bad);
	end = *p + len;

	if (!struct_v || struct_compat > 1) {
		/* there may be a charmap that we can't read */
		*charmap = CEPH_CHARMAP_UNSUPPORTED;
		*p = end;
		return 0;
	}

	ceph_decode_32_safe(p, end, num, bad);
	while (num--) {
		void *opt_end;
		u64 kind;
		int err;

		ceph_decode_64_safe(p, end, kind, bad);
		ceph_decode_8_safe(p, end, struct_v, bad);
		ceph_decode_8_safe(p, end, struct_compat, bad);
		ceph_decode_32_safe(p, end, len, bad);
		ceph_decode_need(p, end, len, bad);
		opt_end = *p + len;

		if (kind == CEPH_OPTMETADATA_CHARMAP) {
			err = parse_charmap(p, opt_end, struct_compat, charmap);
			if (err)
				return err;
		}
		*p = opt_end;
	}
	*p = end;
	return 0;
bad:
	return -EIO;
}
EXPORT_SYMBOL_IF_KUNIT(ceph_parse_optmetadata);

/*
 * Returns NULL if this kernel has no Unicode tables.  All charmaps are then
 * unsupported.
 */
struct unicode_map *ceph_charmap_load(void)
{
	struct unicode_map *um = NULL;

	if (IS_ENABLED(CONFIG_UNICODE))
		um = utf8_load(UTF8_LATEST);
	return IS_ERR(um) ? NULL : um;
}

void ceph_charmap_unload(struct unicode_map *um)
{
	if (IS_ENABLED(CONFIG_UNICODE))
		utf8_unload(um);
}

/*
 * Map a name to its wire name.  @out has room for NAME_MAX bytes.
 *
 * Returns the length of the wire name.  Like ceph-fuse, returns -EACCES for
 * a name that has none.
 */
int __ceph_charmap_map(const struct unicode_map *um, u8 charmap,
		       const char *name, int len, char *out)
{
	const struct qstr str = QSTR_INIT(name, len);
	int ret = -EINVAL;

	if (IS_ENABLED(CONFIG_UNICODE) && um)
		ret = utf8_nfd(um, &str, out, NAME_MAX,
			       charmap == CEPH_CHARMAP_NFD_FOLD);
	return ret == -EINVAL ? -EACCES : ret;
}
EXPORT_SYMBOL_IF_KUNIT(__ceph_charmap_map);

/*
 * The MDS doesn't check an alternate name, so make sure that it can be shown
 * as a name to the user.
 */
bool __ceph_charmap_altname_ok(const char *altname, u32 len)
{
	if (!len || len > NAME_MAX)
		return false;
	if (altname[0] == '.' && (len == 1 || (len == 2 && altname[1] == '.')))
		return false;
	return !memchr(altname, '/', len) && !memchr(altname, '\0', len);
}
EXPORT_SYMBOL_IF_KUNIT(__ceph_charmap_altname_ok);

/*
 * Note the charmap that the MDS sent with a directory.
 *
 * A charmap can only change while the directory is empty and has no
 * snapshots.  Then drop all that we know about its (missing) names.
 */
void __ceph_charmap_update(struct inode *inode, u8 charmap)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);

	lockdep_assert_held(&ci->i_ceph_lock);

	/* the names of snapshots are not mapped */
	if (ceph_snap(inode) == CEPH_SNAPDIR)
		charmap = CEPH_CHARMAP_NONE;
	if (charmap != CEPH_CHARMAP_NONE && !fsc->um)
		charmap = CEPH_CHARMAP_UNSUPPORTED;
	if (charmap == ci->i_charmap)
		return;

	doutc(fsc->client, "%p %llx.%llx charmap %u -> %u\n", inode,
	      ceph_vinop(inode), ci->i_charmap, charmap);
	if (charmap == CEPH_CHARMAP_UNSUPPORTED)
		pr_warn_once_client(fsc->client,
			"directory %llx.%llx has a charmap that this kernel can't apply, no names can be added to it\n",
			ceph_vinop(inode));

	WRITE_ONCE(ci->i_charmap, charmap);
	atomic_inc(&ci->i_shared_gen);
	__ceph_dir_clear_complete(ci);
}

/* Do the names in this directory differ from their wire names? */
bool ceph_charmap_mapped(const struct inode *dir)
{
	return __ceph_charmap_mapped(ceph_inode(dir));
}

/*
 * Look up the names in @dir again, after one was removed or renamed.
 *
 * A file can have a dentry for each spelling of its name that was used.  The
 * VFS only updates the one that it was called with.
 */
void ceph_charmap_expire_dentries(struct inode *dir)
{
	if (ceph_charmap_mapped(dir))
		atomic_inc(&ceph_inode(dir)->i_shared_gen);
}

/*
 * An MDS refuses new names in a directory with a charmap to clients that
 * don't have CEPHFS_FEATURE_CHARMAP.  For a charmap that this client can't
 * apply it has to do so by itself.
 */
int ceph_charmap_may_create(const struct inode *dir)
{
	if (READ_ONCE(ceph_inode(dir)->i_charmap) == CEPH_CHARMAP_UNSUPPORTED)
		return -EPERM;
	return 0;
}

/*
 * Replace a name in @dir by its (unencrypted) wire name.  @name has room for
 * NAME_MAX bytes.
 *
 * Returns the new length or a negative error code.
 */
int ceph_charmap_name(struct inode *dir, char *name, int len)
{
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(dir);
	u8 charmap = READ_ONCE(ceph_inode(dir)->i_charmap);
	char out[NAME_MAX];
	int ret;

	if (charmap != CEPH_CHARMAP_NFD && charmap != CEPH_CHARMAP_NFD_FOLD)
		return len;

	/* the hidden .snap directory is not a name in this directory */
	if (!ceph_in_snap(dir) &&
	    charmap_str_is(name, len, fsc->mount_options->snapdir_name))
		return len;

	/* without the key, users see the encrypted wire names */
	if (IS_ENCRYPTED(dir) && !fscrypt_has_encryption_key(dir))
		return len;

	ret = __ceph_charmap_map(fsc->um, charmap, name, len, out);
	if (ret > 0)
		memcpy(name, out, ret);
	return ret;
}

/* Returns an error if a name in @dir can't be mapped to a wire name. */
int ceph_charmap_check_name(struct inode *dir, const char *name, int len)
{
	char buf[NAME_MAX];
	int ret;

	if (!ceph_charmap_mapped(dir))
		return 0;

	memcpy(buf, name, len);
	ret = ceph_charmap_name(dir, buf, len);
	return ret < 0 ? ret : 0;
}

/*
 * Turn a name that the MDS sent into the one to show to the user.  For an
 * encrypted directory, ceph_fname_to_usr() does that.
 */
void ceph_charmap_show_name(struct inode *dir, char **name, u32 *len,
			    char *altname, u32 altname_len)
{
	if (READ_ONCE(ceph_inode(dir)->i_charmap) != CEPH_CHARMAP_NFD_FOLD ||
	    IS_ENCRYPTED(dir) ||
	    !__ceph_charmap_altname_ok(altname, altname_len))
		return;

	*name = altname;
	*len = altname_len;
}

/*
 * Would a lookup of the name in this readdir entry find it?  It doesn't if
 * the name was added by a client that ignored the charmap.
 */
bool ceph_charmap_entry_ok(struct inode *dir,
			   const struct ceph_mds_reply_dir_entry *rde)
{
	const char *want = rde->wire_name;
	char name[NAME_MAX];
	int want_len = rde->wire_name_len;
	int len;

	if (!ceph_charmap_mapped(dir))
		return true;

	if (IS_ENCRYPTED(dir)) {
		/*
		 * Encrypting each name again just to check it costs too
		 * much.  Without an alternate name, this is the wire name.
		 */
		if (want)
			return true;
		want = rde->name;
		want_len = rde->name_len;
	}

	len = rde->name_len;
	if (!want || len > NAME_MAX)
		return false;
	memcpy(name, rde->name, len);
	len = ceph_charmap_name(dir, name, len);
	return len == want_len && !memcmp(name, want, len);
}
