/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/rcupdate.h>
#include <linux/parser.h>
#include <linux/errno.h>
#include <linux/stringhash.h>

#include "utf8n.h"

int utf8_validate(const struct unicode_map *um, const struct qstr *str)
{
	if (utf8nlen(um, UTF8_NFDI, str->name, str->len) < 0)
		return -1;
	return 0;
}
EXPORT_SYMBOL(utf8_validate);

int utf8_strncmp(const struct unicode_map *um,
		 const struct qstr *s1, const struct qstr *s2)
{
	struct utf8cursor cur1, cur2;
	int c1, c2;

	if (utf8ncursor(&cur1, um, UTF8_NFDI, s1->name, s1->len) < 0)
		return -EINVAL;

	if (utf8ncursor(&cur2, um, UTF8_NFDI, s2->name, s2->len) < 0)
		return -EINVAL;

	do {
		c1 = utf8byte(&cur1);
		c2 = utf8byte(&cur2);

		if (c1 < 0 || c2 < 0)
			return -EINVAL;
		if (c1 != c2)
			return 1;
	} while (c1);

	return 0;
}
EXPORT_SYMBOL(utf8_strncmp);

int utf8_strncasecmp(const struct unicode_map *um,
		     const struct qstr *s1, const struct qstr *s2)
{
	struct utf8cursor cur1, cur2;
	int c1, c2;

	if (utf8ncursor(&cur1, um, UTF8_NFDICF, s1->name, s1->len) < 0)
		return -EINVAL;

	if (utf8ncursor(&cur2, um, UTF8_NFDICF, s2->name, s2->len) < 0)
		return -EINVAL;

	do {
		c1 = utf8byte(&cur1);
		c2 = utf8byte(&cur2);

		if (c1 < 0 || c2 < 0)
			return -EINVAL;
		if (c1 != c2)
			return 1;
	} while (c1);

	return 0;
}
EXPORT_SYMBOL(utf8_strncasecmp);

/* String cf is expected to be a valid UTF-8 casefolded
 * string.
 */
int utf8_strncasecmp_folded(const struct unicode_map *um,
			    const struct qstr *cf,
			    const struct qstr *s1)
{
	struct utf8cursor cur1;
	int c1, c2;
	int i = 0;

	if (utf8ncursor(&cur1, um, UTF8_NFDICF, s1->name, s1->len) < 0)
		return -EINVAL;

	do {
		c1 = utf8byte(&cur1);
		c2 = cf->name[i++];
		if (c1 < 0)
			return -EINVAL;
		if (c1 != c2)
			return 1;
	} while (c1);

	return 0;
}
EXPORT_SYMBOL(utf8_strncasecmp_folded);

int utf8_casefold(const struct unicode_map *um, const struct qstr *str,
		  unsigned char *dest, size_t dlen)
{
	struct utf8cursor cur;
	size_t nlen = 0;

	if (utf8ncursor(&cur, um, UTF8_NFDICF, str->name, str->len) < 0)
		return -EINVAL;

	for (nlen = 0; nlen < dlen; nlen++) {
		int c = utf8byte(&cur);

		dest[nlen] = c;
		if (!c)
			return nlen;
		if (c == -1)
			break;
	}
	return -EINVAL;
}
EXPORT_SYMBOL(utf8_casefold);

/* Append @c to @dest, casefolded if @fold is set. */
static ssize_t utf8_put_char(const struct unicode_map *um, const char *c,
			     size_t clen, unsigned char *dest, size_t dlen,
			     bool fold)
{
	struct utf8cursor cur;
	size_t n = 0;
	int b;

	if (!fold) {
		if (clen > dlen)
			return -ENAMETOOLONG;
		memcpy(dest, c, clen);
		return clen;
	}

	if (utf8ncursor(&cur, um, UTF8_NFDICF, c, clen) < 0)
		return -EINVAL;

	while ((b = utf8byte(&cur))) {
		if (b < 0)
			return -EINVAL;
		if (n == dlen)
			return -ENAMETOOLONG;
		dest[n++] = b;
	}
	return n;
}

/**
 * utf8_nfd - Convert a string to Unicode normalization form D
 *
 * @um: unicode map
 * @str: input string
 * @dest: output buffer, which is not NUL-terminated
 * @dlen: size of @dest
 * @fold: also casefold (C + F) the normalized string
 *
 * The other functions here ignore Default_Ignorable_Code_Points and accept
 * code points that are not assigned.  That is fine for a hash or a compare
 * that only this kernel sees, but not for a name that has to be the same
 * string on every host.  So this function gives plain NFD, as the Unicode
 * standard defines it: ignorable code points are kept, and a string with an
 * unassigned code point is refused, because a later version of Unicode may
 * give that code point a decomposition, a combining class or a case.
 *
 * With @fold, each code point of the NFD string is casefolded, and the
 * result is not normalized again.  This is toCasefold(NFD(X)) in the terms
 * of the Unicode standard.
 *
 * Returns the length of the result, -EINVAL if @str is not valid UTF-8 or
 * has an unassigned code point, -ENAMETOOLONG if @dest is too small.
 */
int utf8_nfd(const struct unicode_map *um, const struct qstr *str,
	     unsigned char *dest, size_t dlen, bool fold)
{
	const char *s = (const char *)str->name;
	size_t left = str->len;
	size_t nlen = 0;

	while (left) {
		struct utf8cursor cur;
		size_t seg = 0;
		bool ignorable = false;
		ssize_t ret;
		int clen = 0, b;

		/*
		 * Ignorable code points have no decomposition and combining
		 * class 0, so nothing is reordered across them.  Normalize
		 * what is in front of the next one, then copy it.
		 */
		while (seg < left) {
			clen = utf8nchar(um, s + seg, left - seg, &ignorable);
			if (clen < 0)
				return -EINVAL;
			if (ignorable)
				break;
			seg += clen;
		}

		if (utf8ncursor(&cur, um, UTF8_NFDI, s, seg) < 0)
			return -EINVAL;

		while ((b = utf8byte(&cur))) {
			char c[4];
			int i, n;

			if (b < 0)
				return -EINVAL;
			c[0] = b;
			n = b < 0x80 ? 1 : b < 0xe0 ? 2 : b < 0xf0 ? 3 : 4;
			for (i = 1; i < n; i++) {
				b = utf8byte(&cur);
				if (b <= 0)
					return -EINVAL;
				c[i] = b;
			}

			ret = utf8_put_char(um, c, n, dest + nlen, dlen - nlen,
					    fold);
			if (ret < 0)
				return ret;
			nlen += ret;
		}
		s += seg;
		left -= seg;

		if (ignorable) {
			if (clen > dlen - nlen)
				return -ENAMETOOLONG;
			memcpy(dest + nlen, s, clen);
			nlen += clen;
			s += clen;
			left -= clen;
		}
	}
	return nlen;
}
EXPORT_SYMBOL(utf8_nfd);

int utf8_casefold_hash(const struct unicode_map *um, const void *salt,
		       struct qstr *str)
{
	struct utf8cursor cur;
	int c;
	unsigned long hash = init_name_hash(salt);

	if (utf8ncursor(&cur, um, UTF8_NFDICF, str->name, str->len) < 0)
		return -EINVAL;

	while ((c = utf8byte(&cur))) {
		if (c < 0)
			return -EINVAL;
		hash = partial_name_hash((unsigned char)c, hash);
	}
	str->hash = end_name_hash(hash);
	return 0;
}
EXPORT_SYMBOL(utf8_casefold_hash);

static const struct utf8data *find_table_version(const struct utf8data *table,
		size_t nr_entries, unsigned int version)
{
	size_t i = nr_entries - 1;

	while (version < table[i].maxage)
		i--;
	if (version > table[i].maxage)
		return NULL;
	return &table[i];
}

struct unicode_map *utf8_load(unsigned int version)
{
	struct unicode_map *um;

	um = kzalloc_obj(struct unicode_map);
	if (!um)
		return ERR_PTR(-ENOMEM);
	um->version = version;

	um->tables = symbol_request(utf8_data_table);
	if (!um->tables)
		goto out_free_um;

	if (!utf8version_is_supported(um, version))
		goto out_symbol_put;
	um->ntab[UTF8_NFDI] = find_table_version(um->tables->utf8nfdidata,
			um->tables->utf8nfdidata_size, um->version);
	if (!um->ntab[UTF8_NFDI])
		goto out_symbol_put;
	um->ntab[UTF8_NFDICF] = find_table_version(um->tables->utf8nfdicfdata,
			um->tables->utf8nfdicfdata_size, um->version);
	if (!um->ntab[UTF8_NFDICF])
		goto out_symbol_put;
	return um;

out_symbol_put:
	symbol_put(utf8_data_table);
out_free_um:
	kfree(um);
	return ERR_PTR(-EINVAL);
}
EXPORT_SYMBOL(utf8_load);

static void utf8_unload_rcu(struct rcu_head *head)
{
	struct unicode_map *um = container_of(head, struct unicode_map, rcu);

	symbol_put(utf8_data_table);
	kfree(um);
}

/*
 * A pathwalk in rcu mode may still be in ->d_hash() or ->d_compare() of a
 * filesystem that is being torn down and read the map through its
 * superblock, so the map and the tables it points to have to outlive the
 * grace period.
 */
void utf8_unload(struct unicode_map *um)
{
	if (um)
		call_rcu(&um->rcu, utf8_unload_rcu);
}
EXPORT_SYMBOL(utf8_unload);

/**
 * utf8_parse_version - Parse a UTF-8 version number from a string
 *
 * @version: input string
 *
 * Returns the parsed version on success, negative code on error
 */
int utf8_parse_version(char *version)
{
	substring_t args[3];
	unsigned int maj, min, rev;
	static const struct match_token token[] = {
		{1, "%u.%u.%u"},
		{0, NULL}
	};

	if (match_token(version, token, args) != 1)
		return -EINVAL;

	if (match_uint(&args[0], &maj) || match_uint(&args[1], &min) ||
	    match_uint(&args[2], &rev))
		return -EINVAL;

	if (maj > U8_MAX || min > U8_MAX || rev > U8_MAX)
		return -EINVAL;
	return UNICODE_AGE(maj, min, rev);
}
EXPORT_SYMBOL(utf8_parse_version);
