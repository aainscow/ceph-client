// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for CephFS charmaps
 *
 * The expected results come from the userspace code: the encoder that the
 * MDS uses for InodeStat, and the calls to ICU in Client::_wrap_name().
 */
#include <kunit/test.h>

#include <linux/err.h>
#include <linux/limits.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unicode.h>
#include <linux/unaligned.h>

#include "../charmap.h"

static const u8 opt_none[] = {
	0x01, 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const u8 opt_nfd[] = {
	0x01, 0x01, 0x22, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x10, 0x00, 0x00, 0x00, 0x01, 0x03, 0x00, 0x00, 0x00, 0x6e,
	0x66, 0x64, 0x04, 0x00, 0x00, 0x00, 0x75, 0x74, 0x66, 0x38,
};

static const u8 opt_nfd_fold[] = {
	0x01, 0x01, 0x22, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x10, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x6e,
	0x66, 0x64, 0x04, 0x00, 0x00, 0x00, 0x75, 0x74, 0x66, 0x38,
};

static const u8 opt_nfc[] = {
	0x01, 0x01, 0x22, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x10, 0x00, 0x00, 0x00, 0x01, 0x03, 0x00, 0x00, 0x00, 0x6e,
	0x66, 0x63, 0x04, 0x00, 0x00, 0x00, 0x75, 0x74, 0x66, 0x38,
};

static const u8 opt_latin1[] = {
	0x01, 0x01, 0x24, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x12, 0x00, 0x00, 0x00, 0x01, 0x03, 0x00, 0x00, 0x00, 0x6e,
	0x66, 0x64, 0x06, 0x00, 0x00, 0x00, 0x6c, 0x61, 0x74, 0x69,
	0x6e, 0x31,
};

static const u8 opt_empty_norm[] = {
	0x01, 0x01, 0x1f, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x0d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04,
	0x00, 0x00, 0x00, 0x75, 0x74, 0x66, 0x38,
};

static const u8 opt_quarantine_fold[] = {
	0x01, 0x01, 0x3d, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x10, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x6e,
	0x66, 0x64, 0x04, 0x00, 0x00, 0x00, 0x75, 0x74, 0x66, 0x38,
	0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x0d, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const u8 opt_quarantine[] = {
	0x01, 0x01, 0x1f, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x0d, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const struct {
	const char *name;
	const u8 *data;
	size_t len;
	u8 charmap;
} opt_tests[] = {
	{ "none", opt_none, sizeof(opt_none), CEPH_CHARMAP_NONE },
	{ "nfd", opt_nfd, sizeof(opt_nfd), CEPH_CHARMAP_NFD },
	{ "nfd_fold", opt_nfd_fold, sizeof(opt_nfd_fold), CEPH_CHARMAP_NFD_FOLD },
	{ "nfc", opt_nfc, sizeof(opt_nfc), CEPH_CHARMAP_UNSUPPORTED },
	{ "latin1", opt_latin1, sizeof(opt_latin1), CEPH_CHARMAP_UNSUPPORTED },
	{ "empty_norm", opt_empty_norm, sizeof(opt_empty_norm), CEPH_CHARMAP_UNSUPPORTED },
	{ "quarantine_fold", opt_quarantine_fold, sizeof(opt_quarantine_fold),
	  CEPH_CHARMAP_NFD_FOLD },
	{ "quarantine", opt_quarantine, sizeof(opt_quarantine), CEPH_CHARMAP_NONE },
};

static int parse(struct kunit *test, const u8 *data, size_t len, u8 *charmap,
		 size_t *used)
{
	/* an exact allocation, for KASAN to catch a read past the end */
	u8 *buf = kunit_kmalloc(test, len, GFP_KERNEL);
	void *p = buf;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	memcpy(buf, data, len);
	ret = ceph_parse_optmetadata(&p, buf + len, charmap);
	*used = p - (void *)buf;
	kunit_kfree(test, buf);
	return ret;
}

static void charmap_parse(struct kunit *test)
{
	size_t used, len;
	u8 charmap;
	int i;

	for (i = 0; i < ARRAY_SIZE(opt_tests); i++) {
		const char *name = opt_tests[i].name;

		charmap = 0xff;
		KUNIT_EXPECT_EQ_MSG(test, parse(test, opt_tests[i].data,
						opt_tests[i].len, &charmap,
						&used), 0, "%s", name);
		KUNIT_EXPECT_EQ_MSG(test, charmap, opt_tests[i].charmap, "%s",
				    name);
		KUNIT_EXPECT_EQ_MSG(test, used, opt_tests[i].len, "%s", name);

		/* cut short anywhere, it is an error */
		for (len = 1; len < opt_tests[i].len; len++)
			KUNIT_EXPECT_EQ_MSG(test,
					    parse(test, opt_tests[i].data, len,
						  &charmap, &used),
					    -EIO, "%s at %zu", name, len);
	}
}

/* Lengths and counts that don't fit in what surrounds them. */
static void charmap_parse_bad_len(struct kunit *test)
{
	/* option count, charmap length, normalization, encoding length */
	static const int off[] = { 6, 20, 25, 32 };
	u8 buf[sizeof(opt_nfd)];
	size_t used;
	u8 charmap;
	int i;

	for (i = 0; i < ARRAY_SIZE(off); i++) {
		memcpy(buf, opt_nfd, sizeof(buf));
		put_unaligned_le32(get_unaligned_le32(buf + off[i]) + 1,
				   buf + off[i]);
		KUNIT_EXPECT_EQ_MSG(test, parse(test, buf, sizeof(buf),
						&charmap, &used),
				    -EIO, "offset %d", off[i]);

		put_unaligned_le32(U32_MAX, buf + off[i]);
		KUNIT_EXPECT_EQ_MSG(test, parse(test, buf, sizeof(buf),
						&charmap, &used),
				    -EIO, "offset %d", off[i]);
	}
}

/* Encodings from the future. */
static void charmap_parse_compat(struct kunit *test)
{
	u8 buf[sizeof(opt_nfd)];
	size_t used;
	u8 charmap;

	/* a newer charmap that is still compatible */
	memcpy(buf, opt_nfd, sizeof(buf));
	buf[18] = 2;
	KUNIT_EXPECT_EQ(test, parse(test, buf, sizeof(buf), &charmap, &used), 0);
	KUNIT_EXPECT_EQ(test, charmap, CEPH_CHARMAP_NFD);

	/* and one that isn't */
	buf[19] = 2;
	KUNIT_EXPECT_EQ(test, parse(test, buf, sizeof(buf), &charmap, &used), 0);
	KUNIT_EXPECT_EQ(test, charmap, CEPH_CHARMAP_UNSUPPORTED);
	KUNIT_EXPECT_EQ(test, used, sizeof(buf));

	/* incompatible metadata: it may hold a charmap */
	memcpy(buf, opt_nfd, sizeof(buf));
	buf[1] = 2;
	KUNIT_EXPECT_EQ(test, parse(test, buf, sizeof(buf), &charmap, &used), 0);
	KUNIT_EXPECT_EQ(test, charmap, CEPH_CHARMAP_UNSUPPORTED);
	KUNIT_EXPECT_EQ(test, used, sizeof(buf));

	/* another kind of metadata */
	memcpy(buf, opt_nfd, sizeof(buf));
	buf[10] = 77;
	KUNIT_EXPECT_EQ(test, parse(test, buf, sizeof(buf), &charmap, &used), 0);
	KUNIT_EXPECT_EQ(test, charmap, CEPH_CHARMAP_NONE);
}

/* The wire names that ceph-fuse sends, NULL if it or this client refuses. */
static const struct {
	const char *name;
	const char *nfd;
	const char *folded;
} name_tests[] = {
	{ "README", "README", "readme" },
	{ "Gr\xc3\xbc\xc3\x9f" "e", "Gru\xcc\x88\xc3\x9f" "e", "gru\xcc\x88sse" },
	{ "Gru\xcc\x88\xc3\x9f" "e", "Gru\xcc\x88\xc3\x9f" "e", "gru\xcc\x88sse" },
	{ "GR\xc3\x9cSSE", "GRU\xcc\x88SSE", "gru\xcc\x88sse" },
	{ "\xce\xa3\xce\x91\xcf\x82", "\xce\xa3\xce\x91\xcf\x82",
	  "\xcf\x83\xce\xb1\xcf\x83" },
	{ "My\xc2\xad" "File", "My\xc2\xad" "File", "my\xc2\xad" "file" },
	{ "\xed\x95\x9c", "\xe1\x84\x92\xe1\x85\xa1\xe1\x86\xab",
	  "\xe1\x84\x92\xe1\x85\xa1\xe1\x86\xab" },
	{ "\xf0\x9f\xab\xa0", NULL, NULL },	/* newer than Unicode 12.1 */
	{ "bad\xff", NULL, NULL },
};

static struct unicode_map *load(struct kunit *test)
{
	struct unicode_map *um = utf8_load(UTF8_LATEST);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, um);
	return um;
}

static void check_name(struct kunit *test, struct unicode_map *um, u8 charmap,
		       const char *name, const char *want)
{
	/* the size of the buffer that callers have, for KASAN */
	char *out = kunit_kmalloc(test, NAME_MAX, GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, out);
	ret = __ceph_charmap_map(um, charmap, name, strlen(name), out);
	if (!want) {
		KUNIT_EXPECT_EQ_MSG(test, ret, -EACCES, "%*pE",
				    (int)strlen(name), name);
	} else {
		KUNIT_EXPECT_EQ_MSG(test, ret, (int)strlen(want), "%*pE",
				    (int)strlen(name), name);
		if (ret == strlen(want))
			KUNIT_EXPECT_MEMEQ(test, out, want, ret);
	}
	kunit_kfree(test, out);
}

static void charmap_names(struct kunit *test)
{
	struct unicode_map *um = load(test);
	int i;

	for (i = 0; i < ARRAY_SIZE(name_tests); i++) {
		check_name(test, um, CEPH_CHARMAP_NFD, name_tests[i].name,
			   name_tests[i].nfd);
		check_name(test, um, CEPH_CHARMAP_NFD_FOLD, name_tests[i].name,
			   name_tests[i].folded);
	}

	/* without tables, no name can be mapped */
	check_name(test, NULL, CEPH_CHARMAP_NFD, "README", NULL);
	utf8_unload(um);
}

/* Mapping can make a name longer or shorter. */
static void charmap_name_len(struct kunit *test)
{
	struct unicode_map *um = load(test);
	char *out = kunit_kmalloc(test, NAME_MAX, GFP_KERNEL);
	char name[NAME_MAX + 1];
	int i;

	KUNIT_ASSERT_NOT_NULL(test, out);

	memset(name, 'A', NAME_MAX);
	KUNIT_EXPECT_EQ(test, __ceph_charmap_map(um, CEPH_CHARMAP_NFD_FOLD,
						 name, NAME_MAX, out),
			NAME_MAX);

	/* 85 letters U WITH DIAERESIS: 170 bytes, 255 when decomposed */
	for (i = 0; i < 86; i++)
		memcpy(name + 2 * i, "\xc3\x9c", 2);
	KUNIT_EXPECT_EQ(test, __ceph_charmap_map(um, CEPH_CHARMAP_NFD, name,
						 170, out), 255);
	KUNIT_EXPECT_EQ(test, __ceph_charmap_map(um, CEPH_CHARMAP_NFD, name,
						 172, out), -ENAMETOOLONG);

	/* 85 letters CAPITAL SHARP S: 255 bytes, 170 when folded */
	for (i = 0; i < 85; i++)
		memcpy(name + 3 * i, "\xe1\xba\x9e", 3);
	KUNIT_EXPECT_EQ(test, __ceph_charmap_map(um, CEPH_CHARMAP_NFD_FOLD,
						 name, 255, out), 170);
	utf8_unload(um);
}

static void charmap_altnames(struct kunit *test)
{
	char name[NAME_MAX + 1];

	memset(name, 'a', sizeof(name));
	KUNIT_EXPECT_TRUE(test, __ceph_charmap_altname_ok("README", 6));
	KUNIT_EXPECT_TRUE(test, __ceph_charmap_altname_ok("...", 3));
	KUNIT_EXPECT_TRUE(test, __ceph_charmap_altname_ok(".a", 2));
	KUNIT_EXPECT_TRUE(test, __ceph_charmap_altname_ok(name, NAME_MAX));
	KUNIT_EXPECT_FALSE(test, __ceph_charmap_altname_ok(name, NAME_MAX + 1));
	KUNIT_EXPECT_FALSE(test, __ceph_charmap_altname_ok(NULL, 0));
	KUNIT_EXPECT_FALSE(test, __ceph_charmap_altname_ok(".", 1));
	KUNIT_EXPECT_FALSE(test, __ceph_charmap_altname_ok("..", 2));
	KUNIT_EXPECT_FALSE(test, __ceph_charmap_altname_ok("a/b", 3));
	KUNIT_EXPECT_FALSE(test, __ceph_charmap_altname_ok("a\0b", 3));
}

static struct kunit_case charmap_test_cases[] = {
	KUNIT_CASE(charmap_parse),
	KUNIT_CASE(charmap_parse_bad_len),
	KUNIT_CASE(charmap_parse_compat),
	KUNIT_CASE(charmap_names),
	KUNIT_CASE(charmap_name_len),
	KUNIT_CASE(charmap_altnames),
	{}
};

static struct kunit_suite charmap_test_suite = {
	.name = "ceph_charmap",
	.test_cases = charmap_test_cases,
};

kunit_test_suite(charmap_test_suite);

MODULE_DESCRIPTION("KUnit tests for CephFS charmaps");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
