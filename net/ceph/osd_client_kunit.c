// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for request targeting (pool migrations, EC direct reads) and
 * EC split reads, included from osd_client.c for its static functions.
 */
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kthread.h>

#include "osdmap_kunit.h"

static void ec_direct_read_pool_test(struct kunit *test)
{
	struct ceph_pg_pool_info pi = {
		.type = CEPH_POOL_TYPE_EC,
		.size = 3,
		.flags = CEPH_POOL_FLAG_EC_OPTIMIZATIONS |
			 CEPH_POOL_FLAG_CLIENT_SPLIT_READS,
		.read_tier = -1,
		.write_tier = -1,
		.tier_of = -1,
		.num_zones = 1,
	};
	struct ceph_osd_request_target t = {
		.flags = CEPH_OSD_FLAG_READ | CEPH_OSD_FLAG_BALANCE_READS,
	};

	KUNIT_EXPECT_TRUE(test, ec_direct_read_pool(&t, &pi));

	t.flags = CEPH_OSD_FLAG_READ;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));

	/* localized reads only split for a pool over zones */
	t.flags = CEPH_OSD_FLAG_READ | CEPH_OSD_FLAG_LOCALIZE_READS;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));
	pi.size = 6;
	pi.num_zones = 2;
	KUNIT_EXPECT_TRUE(test, ec_direct_read_pool(&t, &pi));

	t.flags = CEPH_OSD_FLAG_WRITE | CEPH_OSD_FLAG_BALANCE_READS;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));

	t.flags = CEPH_OSD_FLAG_READ | CEPH_OSD_FLAG_BALANCE_READS;
	pi.flags &= ~CEPH_POOL_FLAG_CLIENT_SPLIT_READS;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));
	pi.flags |= CEPH_POOL_FLAG_CLIENT_SPLIT_READS | CEPH_POOL_FLAG_CRIMSON;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));
	pi.flags &= ~CEPH_POOL_FLAG_CRIMSON;
	pi.flags |= CEPH_POOL_FLAG_EIO;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));
	pi.flags &= ~CEPH_POOL_FLAG_EIO;
	pi.has_tiers = true;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));
	pi.has_tiers = false;
	pi.tier_of = 3;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));
	pi.tier_of = -1;
	pi.dedup_tier = 3;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));
	pi.dedup_tier = 0;
	pi.type = CEPH_POOL_TYPE_REP;
	KUNIT_EXPECT_FALSE(test, ec_direct_read_pool(&t, &pi));
}

/* k = 2, 4 KiB chunks */
static const struct ceph_pg_pool_info ec21_pool = {
	.type = CEPH_POOL_TYPE_EC,
	.size = 3,
	.flags = CEPH_POOL_FLAG_EC_OPTIMIZATIONS |
		 CEPH_POOL_FLAG_CLIENT_SPLIT_READS,
	.read_tier = -1,
	.write_tier = -1,
	.tier_of = -1,
	.stripe_width = 8192,
	.ec_data_shard_count = 2,
	.num_zones = 1,
};

static int test_direct_read_shard(const struct ceph_pg_pool_info *pi,
				  const struct ceph_osds *acting, u64 off,
				  u64 len)
{
	struct ceph_osd_request_target t = {
		.flags = CEPH_OSD_FLAG_READ | CEPH_OSD_FLAG_BALANCE_READS,
		.ec_read_off = off,
		.ec_read_len = len,
	};

	return ec_direct_read_shard(NULL, &t, pi, acting);
}

static void ec_direct_read_shard_test(struct kunit *test)
{
	static const struct {
		u64 off, len;
		int shard;
	} cases[] = {
		{ 0, 4096, 0 },
		{ 4096, 4096, 1 },
		{ 8192, 100, 0 },	/* the next stripe */
		{ 12293, 10, 1 },
		{ 4000, 200, -1 },	/* two chunks */
		{ 0, 0, -1 },
	};
	struct ceph_pg_pool_info pi = ec21_pool;
	struct ceph_osds acting = { .size = 3, .osds = { 10, 11, 12 } };
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++)
		KUNIT_EXPECT_EQ_MSG(test,
				    test_direct_read_shard(&pi, &acting,
							   cases[i].off,
							   cases[i].len),
				    cases[i].shard, "%llu~%llu",
				    cases[i].off, cases[i].len);

	/* k from the non-primary shards of a Tentacle pool */
	pi.ec_data_shard_count = 0;
	__set_bit(1, pi.nonprimary_shards);
	KUNIT_EXPECT_EQ(test, test_direct_read_shard(&pi, &acting, 4096, 1), 1);

	/* the shard mapping */
	pi.shard_mapping_len = 3;
	pi.shard_mapping[0] = 1;
	pi.shard_mapping[1] = 0;
	pi.shard_mapping[2] = 2;
	KUNIT_EXPECT_EQ(test, test_direct_read_shard(&pi, &acting, 0, 1), 1);
	pi.shard_mapping_len = 40;
	KUNIT_EXPECT_EQ(test, test_direct_read_shard(&pi, &acting, 0, 1), -1);
	pi.shard_mapping_len = 0;

	/* no OSD for the shard */
	acting.osds[1] = CRUSH_ITEM_NONE;
	KUNIT_EXPECT_EQ(test, test_direct_read_shard(&pi, &acting, 4096, 1),
			-1);
}

/* ec_shard_bytes() the slow way: byte by byte */
static u64 test_shard_bytes(u64 off, u64 len, u32 chunk, u32 k, u32 raw)
{
	u64 b, n = 0;

	for (b = off; b < off + len; b++) {
		u64 c = div_u64(b, chunk);

		if (do_div(c, k) == raw)
			n++;
	}
	return n;
}

/* Every range within three stripes of a layout, for data shard @raw. */
static void test_shard_bytes_layout(struct kunit *test, u32 chunk, u32 k,
				    u32 raw)
{
	u64 span = 3ULL * chunk * k, off, len, got, want;

	for (off = 0; off <= span; off++) {
		for (len = 0; off + len <= span; len++) {
			got = ec_shard_bytes(off, len, chunk, k, raw);
			want = test_shard_bytes(off, len, chunk, k, raw);
			KUNIT_EXPECT_EQ_MSG(test, got, want,
					    "chunk %u k %u raw %u %llu~%llu",
					    chunk, k, raw, off, len);
		}
	}
}

static void ec_shard_bytes_test(struct kunit *test)
{
	u32 chunk, k, raw;
	u64 off;

	KUNIT_EXPECT_EQ(test, ec_shard_bytes(0, 8192, 4096, 2, 0), 4096);
	KUNIT_EXPECT_EQ(test, ec_shard_bytes(0, 8192, 4096, 2, 1), 4096);
	/* 3096 + 2808 in chunks 0 and 2, 4096 in chunk 1 */
	KUNIT_EXPECT_EQ(test, ec_shard_bytes(1000, 10000, 4096, 2, 0), 5904);
	KUNIT_EXPECT_EQ(test, ec_shard_bytes(1000, 10000, 4096, 2, 1), 4096);
	KUNIT_EXPECT_EQ(test, ec_shard_bytes(4096, 4096, 4096, 4, 3), 0);

	for (k = 1; k <= 4; k++) {
		for (chunk = 1; chunk <= 5; chunk += 2) {
			for (raw = 0; raw < k; raw++)
				test_shard_bytes_layout(test, chunk, k, raw);
		}
	}

	/* a stripe_width near U32_MAX: 5 bytes into shard 1 of stripe 3 */
	chunk = 0x7ffff800;
	off = 3ULL * 2 * chunk + chunk + 5;
	KUNIT_EXPECT_EQ(test, ec_shard_bytes(off, chunk, chunk, 2, 1),
			chunk - 5);
	KUNIT_EXPECT_EQ(test, ec_shard_bytes(off, chunk, chunk, 2, 0), 5);
	/* a stripe far into a large object */
	KUNIT_EXPECT_EQ(test,
			ec_shard_bytes(1ULL << 40, 8 << 20, 1 << 20, 8, 7),
			1 << 20);
}

/* 2+1 over two zones */
static void ec_choose_read_shard_test(struct kunit *test)
{
	struct ceph_pg_pool_info pi = ec21_pool;
	struct ceph_osds acting = {
		.size = 6, .osds = { 10, 11, 12, 13, 14, 15 }
	};
	bool seen[6] = {};
	int i;

	pi.size = 6;
	pi.num_zones = 2;
	KUNIT_EXPECT_EQ(test, ec_choose_read_shard(&pi, &acting, 0, 1), 1);
	KUNIT_EXPECT_EQ(test, ec_choose_read_shard(&pi, &acting, 1, 1), 4);

	/* balanced: each zone */
	for (i = 0; i < 100; i++)
		seen[ec_choose_read_shard(&pi, &acting, -1, 1)] = true;
	KUNIT_EXPECT_TRUE(test, seen[1] && seen[4]);

	/* no OSD in the local zone: no other zone, the primary reads */
	acting.osds[4] = CRUSH_ITEM_NONE;
	KUNIT_EXPECT_EQ(test, ec_choose_read_shard(&pi, &acting, 1, 1), -1);
	/* balanced: the zone that has one */
	for (i = 0; i < 20; i++)
		KUNIT_EXPECT_EQ(test, ec_choose_read_shard(&pi, &acting, -1, 1),
				1);
}

struct migration_test {
	struct ceph_osd_client osdc;
	struct ceph_osd_request_target t;
	u32 seed;		/* raw seed of the object in pool 1 */
};

static struct ceph_pg_pool_info *test_add_pool(struct kunit *test,
					       struct ceph_osdmap *map, s64 id)
{
	struct ceph_pg_pool_info *pi = kzalloc_obj(*pi, GFP_KERNEL);
	struct rb_node **n = &map->pg_pools.rb_node, *parent = NULL;

	KUNIT_ASSERT_NOT_NULL(test, pi);
	pi->id = id;
	pi->type = CEPH_POOL_TYPE_REP;
	pi->size = 3;
	pi->object_hash = CEPH_STR_HASH_RJENKINS;
	pi->pg_num = 1;
	pi->pgp_num = 1;
	pi->read_tier = -1;
	pi->write_tier = -1;
	pi->migration_src = -1;
	pi->migration_target = -1;
	pi->migration_root = -1;
	pi->num_zones = 1;

	while (*n) {
		parent = *n;
		if (id < rb_entry(parent, struct ceph_pg_pool_info, node)->id)
			n = &parent->rb_left;
		else
			n = &parent->rb_right;
	}
	rb_link_node(&pi->node, parent, n);
	rb_insert_color(&pi->node, &map->pg_pools);
	return pi;
}

static void test_set_migrating(struct kunit *test,
			       struct ceph_pg_pool_info *pi, bool migrating)
{
	kfree(pi->migrating_pgs);
	pi->migrating_pgs = NULL;
	pi->num_migrating_pgs = 0;
	if (migrating) {
		pi->migrating_pgs = kzalloc_obj(u32, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, pi->migrating_pgs);
		pi->num_migrating_pgs = 1;	/* PG 0, the only one */
	}
}

/* Set PG 0 of pool 1's watermark, in the objects' order, past "obj"? */
static void test_set_wm(struct kunit *test, struct migration_test *mt,
			const char *name)
{
	struct ceph_pg pgid = { .pool = 1, .seed = 0 };
	struct migration_wm *mw;

	mw = lookup_migration_wm(&mt->osdc.migration_wms, &pgid);
	if (mw) {
		erase_migration_wm(&mt->osdc.migration_wms, mw);
		free_migration_wm(mw);
	}
	if (!name)
		return;

	mw = alloc_migration_wm();
	KUNIT_ASSERT_NOT_NULL(test, mw);
	mw->pgid = pgid;
	mw->wm = kzalloc_obj(*mw->wm, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mw->wm);
	mw->wm->oid = kstrdup(name, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mw->wm->oid);
	mw->wm->oid_len = strlen(name);
	mw->wm->snapid = CEPH_NOSNAP;
	mw->wm->hash = mt->seed;
	mw->wm->pool = 1;
	ceph_hoid_build_hash_cache(mw->wm);
	insert_migration_wm(&mt->osdc.migration_wms, mw);
}

/*
 * The pool that calc_migration_target() sends "obj" in @pool to, @forced
 * if its pool has the request sent again.
 */
static s64 __test_route(struct kunit *test, struct migration_test *mt,
			s64 pool, bool forced)
{
	struct ceph_pg_pool_info *pi;

	pi = ceph_pg_pool_by_id(mt->osdc.osdmap, pool);
	KUNIT_ASSERT_NOT_NULL(test, pi);
	mt->t.target_oloc.pool = pool;
	if (calc_migration_target(&mt->osdc, &mt->t, &pi, forced))
		return -ENOENT;

	KUNIT_EXPECT_EQ(test, mt->t.target_oloc.pool, pi->id);
	return pi->id;
}

static s64 test_route(struct kunit *test, struct migration_test *mt,
		      s64 pool)
{
	return __test_route(test, mt, pool, false);
}

static void calc_migration_target_test(struct kunit *test)
{
	struct migration_test *mt = kunit_kzalloc(test, sizeof(*mt),
						  GFP_KERNEL);
	struct ceph_pg_pool_info *src, *dst, *dst2;
	struct ceph_pg raw_pgid;

	KUNIT_ASSERT_NOT_NULL(test, mt);
	mt->osdc.osdmap = ceph_osdmap_alloc();
	KUNIT_ASSERT_NOT_NULL(test, mt->osdc.osdmap);
	mt->osdc.migration_wms = RB_ROOT;
	ceph_oid_init(&mt->t.target_oid);
	ceph_oid_printf(&mt->t.target_oid, "obj");
	ceph_oloc_init(&mt->t.target_oloc);

	src = test_add_pool(test, mt->osdc.osdmap, 1);
	dst = test_add_pool(test, mt->osdc.osdmap, 2);
	mt->t.target_oloc.pool = 1;
	__ceph_object_locator_to_pg(src, &mt->t.target_oid,
				    &mt->t.target_oloc, &raw_pgid);
	mt->seed = raw_pgid.seed;

	/* no migration */
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 1), 1);

	/* 1 migrates to 2, which has the name */
	src->migration_target = 2;
	dst->migration_src = 1;
	dst->migration_root = 1;
	src->lowest_migrated_pg = 1;	/* PG 0 not started */
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 1), 1);
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 2), 1);

	/* PG 0 migrating, below or above its watermark */
	test_set_migrating(test, src, true);
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 2), 1);
	test_set_wm(test, mt, "zzz");
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 2), 2);
	test_set_wm(test, mt, "aaa");
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 2), 1);
	test_set_wm(test, mt, NULL);

	/*
	 * PG 0 migrated.  A request that is sent again as its pool has it
	 * goes to the source, which may have applied it.
	 */
	test_set_migrating(test, src, false);
	src->lowest_migrated_pg = 0;
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 1), 2);
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 2), 2);
	KUNIT_EXPECT_EQ(test, __test_route(test, mt, 1, true), 1);
	KUNIT_EXPECT_EQ(test, __test_route(test, mt, 2, true), 1);

	/* an EIO target fails the ops */
	src->lowest_migrated_pg = 1;
	dst->flags |= CEPH_POOL_FLAG_EIO;
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 1), 2);
	KUNIT_EXPECT_EQ(test, __test_route(test, mt, 1, true), 2);
	dst->flags &= ~CEPH_POOL_FLAG_EIO;

	/* finished */
	dst->migration_src = -1;
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 1), 2);
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 2), 2);
	KUNIT_EXPECT_EQ(test, __test_route(test, mt, 1, true), 1);
	KUNIT_EXPECT_EQ(test, __test_route(test, mt, 2, true), 1);

	/* then 2 migrates to 3: from the root, on to the latest source */
	dst2 = test_add_pool(test, mt->osdc.osdmap, 3);
	src->migration_target = 3;
	dst->migration_target = 3;
	dst->migration_root = -1;
	dst2->migration_src = 2;
	dst2->migration_root = 1;
	dst->lowest_migrated_pg = 1;
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 3), 2);
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 1), 2);
	dst->lowest_migrated_pg = 0;
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 3), 3);

	/* a pool that is gone */
	src->migration_target = 9;
	KUNIT_EXPECT_EQ(test, test_route(test, mt, 1), -ENOENT);

	ceph_oid_destroy(&mt->t.target_oid);
	ceph_osdmap_destroy(mt->osdc.osdmap);
}

static struct ceph_osd_request *test_alloc_req(struct kunit *test,
					       int num_ops)
{
	struct ceph_osd_request *req;

	req = kunit_kzalloc(test, struct_size(req, r_ops, num_ops),
			    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->r_num_ops = num_ops;
	return req;
}

static struct page **test_alloc_pages(struct kunit *test, int n)
{
	struct page **pages = ceph_alloc_page_vector(n, GFP_KERNEL);

	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	return pages;
}

/*
 * A sub-read of @shard whose versions reply has @n entries: a
 * GET_INTERNAL_VERSIONS reply if @v1.
 */
static void test_set_versions(struct kunit *test, struct ec_split_sub *sub,
			      int shard, const int (*vers)[3], int n, bool v1)
{
	struct ceph_osd_req_op *op;
	void *base, *p;
	int i;

	sub->shard = shard;
	if (!sub->req)
		sub->req = test_alloc_req(test, 2);
	op = &sub->req->r_ops[sub->req->r_num_ops - 1];
	if (!op->raw_data_in.pages) {
		op->raw_data_in.type = CEPH_OSD_DATA_TYPE_PAGES;
		op->raw_data_in.pages = test_alloc_pages(test, 1);
	}

	base = kmap_local_page(op->raw_data_in.pages[0]);
	p = base;
	if (!v1)
		ceph_start_encoding(&p, 1, 1, 4 + n * (1 + 8 + 4));
	ceph_encode_32(&p, n);
	for (i = 0; i < n; i++) {
		ceph_encode_8(&p, vers[i][0]);		/* shard */
		ceph_encode_64(&p, vers[i][1]);		/* version */
		ceph_encode_32(&p, vers[i][2]);		/* epoch */
	}
	op->outdata_len = p - base;
	kunmap_local(base);
}

static void test_free_versions(struct ceph_ec_split *sp)
{
	int i;

	for (i = 0; i < sp->num_subs; i++) {
		struct ceph_osd_request *req = sp->subs[i].req;
		struct ceph_osd_req_op *op = &req->r_ops[req->r_num_ops - 1];

		ceph_release_page_vector(op->raw_data_in.pages, 1);
	}
	kfree(sp);
}

/* A request that is never sent, to own a split read in pure tests */
static struct ceph_osd_request *test_unsent_req(struct kunit *test)
{
	struct ceph_osd_request *req = kunit_kzalloc(test, sizeof(*req),
						     GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, req);
	return req;
}

static void ec_split_versions_test(struct kunit *test)
{
	static const int same[][3] = { { 0, 5, 1 }, { 1, 5, 1 }, { 2, 5, 1 } };
	static const int newer[][3] = { { 0, 6, 1 }, { 1, 6, 1 }, { 2, 6, 1 } };
	static const int newer_epoch[][3] = {
		{ 0, 2, 2 }, { 1, 5, 1 }, { 2, 5, 1 }
	};
	static const int partial[][3] = { { 0, 6, 1 }, { 2, 6, 1 } };
	struct ceph_ec_split *sp;
	int i;

	sp = alloc_ec_split(test_unsent_req(test), 4096, 3, 3);
	KUNIT_ASSERT_NOT_NULL(test, sp);
	KUNIT_EXPECT_EQ(test, sp->num_subs, 3);

	for (i = 0; i < 3; i++)
		test_set_versions(test, &sp->subs[i], i, same, 3, false);
	KUNIT_EXPECT_TRUE(test, ec_split_versions_match(sp));

	/* shard 1 read before a write that the others saw */
	test_set_versions(test, &sp->subs[0], 0, newer, 3, false);
	test_set_versions(test, &sp->subs[2], 2, newer, 3, false);
	KUNIT_EXPECT_FALSE(test, ec_split_versions_match(sp));

	/*
	 * The newest shard, by epoch whatever the version, agrees on the
	 * others: a write of shard 0 alone.  Taking the highest version for
	 * the newest would fail it.
	 */
	test_set_versions(test, &sp->subs[0], 0, newer_epoch, 3, false);
	test_set_versions(test, &sp->subs[1], 1, same, 3, false);
	test_set_versions(test, &sp->subs[2], 2, same, 3, false);
	KUNIT_EXPECT_TRUE(test, ec_split_versions_match(sp));

	/* the newest shard doesn't know shard 1's version */
	test_set_versions(test, &sp->subs[0], 0, partial, 2, false);
	test_set_versions(test, &sp->subs[2], 2, newer, 3, false);
	KUNIT_EXPECT_FALSE(test, ec_split_versions_match(sp));

	/* shard 1 doesn't know its own */
	test_set_versions(test, &sp->subs[0], 0, newer, 3, false);
	test_set_versions(test, &sp->subs[1], 1, partial, 2, false);
	KUNIT_EXPECT_FALSE(test, ec_split_versions_match(sp));

	test_free_versions(sp);
}

/* Shard @raw's chunks of [0, 3 * 4096 + 100), each filled with 'A' + c. */
static void test_set_chunks(struct kunit *test, struct ec_split_sub *sub,
			    int raw, u32 len)
{
	struct ceph_osd_req_op *op;
	u32 c, off = 0;

	sub->req = test_alloc_req(test, 2);
	sub->used = 0;
	op = &sub->req->r_ops[0];
	op->extent.osd_data.type = CEPH_OSD_DATA_TYPE_PAGES;
	op->extent.osd_data.pages = test_alloc_pages(test, 3);
	op->outdata_len = len;
	for (c = raw; off < len; c += 2) {
		u32 n = min_t(u32, 4096, len - off);
		struct page **pages = op->extent.osd_data.pages;
		char *p = kmap_local_page(pages[off >> PAGE_SHIFT]);

		memset(p + offset_in_page(off), 'A' + c, n);
		kunmap_local(p);
		off += n;
	}
}

static void ec_split_assemble_test(struct kunit *test)
{
	static const u32 lens[][2] = {
		{ 4096 + 4096, 4096 + 100 },	/* all of it */
		{ 4096 + 4096, 2000 },		/* the object ends in chunk 1 */
	};
	struct ceph_osd_request *req = test_alloc_req(test, 1);
	struct ceph_osd_req_op *op = &req->r_ops[0];
	struct ceph_ec_split *sp;
	int i, j;

	sp = alloc_ec_split(req, 4096, 2, 2);
	KUNIT_ASSERT_NOT_NULL(test, sp);
	sp->raw_sub[0] = 0;
	sp->raw_sub[1] = 1;
	op->op = CEPH_OSD_OP_READ;
	op->extent.offset = 0;
	op->extent.length = 3 * 4096 + 100;
	op->extent.osd_data.type = CEPH_OSD_DATA_TYPE_PAGES;
	op->extent.osd_data.pages = test_alloc_pages(test, 5);

	for (i = 0; i < ARRAY_SIZE(lens); i++) {
		u64 expect = lens[i][1] < 4096 ? 4096 + lens[i][1] :
						 3 * 4096 + 100;
		u64 len, off;

		test_set_chunks(test, &sp->subs[0], 0, lens[i][0]);
		test_set_chunks(test, &sp->subs[1], 1, lens[i][1]);
		len = ec_split_assemble(sp);
		KUNIT_EXPECT_EQ(test, len, expect);

		for (off = 0; off < len; off += 512) {
			struct page **pages = op->extent.osd_data.pages;
			char *p = kmap_local_page(pages[off >> PAGE_SHIFT]);
			char got = p[offset_in_page(off)];

			kunmap_local(p);
			KUNIT_EXPECT_EQ_MSG(test, got, 'A' + (int)(off / 4096),
					    "off %llu", off);
		}
		for (j = 0; j < 2; j++) {
			struct ceph_osd_req_op *sop;

			sop = &sp->subs[j].req->r_ops[0];
			ceph_release_page_vector(sop->extent.osd_data.pages, 3);
		}
	}
	ceph_release_page_vector(op->extent.osd_data.pages, 5);
	kfree(sp);
}

/*
 * The time to assemble a split read of @len bytes in chunks of
 * TEST_COST_SEG bytes, read from two shards, into data that is one bio_vec
 * per chunk: as bvecs (@as_iter false) or as an iov_iter over them.  The
 * least of three runs.  Small chunks keep the test's memory small: what
 * the copy costs beyond the bytes depends on the number of chunks and
 * bio_vecs.
 */
#define TEST_COST_SEG	512

static u64 test_assemble_ns(struct kunit *test, u32 len, bool as_iter)
{
	struct ceph_osd_request *req = test_alloc_req(test, 1);
	struct ceph_osd_req_op *op = &req->r_ops[0];
	u32 npages = len >> PAGE_SHIFT, nsegs = len / TEST_COST_SEG, i;
	struct ceph_ec_split *sp;
	struct bio_vec *bvecs;
	struct page **pages;
	u64 best = U64_MAX;
	int run, j;

	sp = alloc_ec_split(req, TEST_COST_SEG, 2, 2);
	KUNIT_ASSERT_NOT_NULL(test, sp);
	sp->raw_sub[0] = 0;
	sp->raw_sub[1] = 1;
	pages = ceph_alloc_page_vector(npages, GFP_KERNEL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	bvecs = kvcalloc(nsegs, sizeof(*bvecs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bvecs);
	for (i = 0; i < nsegs; i++)
		bvec_set_page(&bvecs[i],
			      pages[i * TEST_COST_SEG >> PAGE_SHIFT],
			      TEST_COST_SEG,
			      offset_in_page(i * TEST_COST_SEG));

	op->op = CEPH_OSD_OP_READ;
	op->extent.offset = 0;
	op->extent.length = len;
	for (j = 0; j < 2; j++) {
		struct ec_split_sub *sub = &sp->subs[j];
		struct ceph_osd_req_op *sop;
		struct page **spages;

		sub->req = test_alloc_req(test, 2);
		sop = &sub->req->r_ops[0];
		spages = ceph_alloc_page_vector(npages / 2, GFP_KERNEL);
		KUNIT_ASSERT_FALSE(test, IS_ERR(spages));
		for (i = 0; i < npages / 2; i++)
			memset(page_address(spages[i]), 'a' + j, PAGE_SIZE);
		sop->extent.osd_data.type = CEPH_OSD_DATA_TYPE_PAGES;
		sop->extent.osd_data.pages = spages;
		sop->outdata_len = len / 2;
	}

	for (run = 0; run < 3; run++) {
		u64 t;

		if (as_iter) {
			op->extent.osd_data.type = CEPH_OSD_DATA_TYPE_ITER;
			iov_iter_bvec(&op->extent.osd_data.iter, ITER_DEST,
				      bvecs, nsegs, len);
		} else {
			op->extent.osd_data.type = CEPH_OSD_DATA_TYPE_BVECS;
			op->extent.osd_data.bvec_pos = (struct ceph_bvec_iter){
				.bvecs = bvecs, .iter = { .bi_size = len },
			};
		}
		sp->subs[0].used = 0;
		sp->subs[1].used = 0;
		for (i = 0; i < npages; i++)
			memset(page_address(pages[i]), 0, PAGE_SIZE);

		t = ktime_get_ns();
		KUNIT_ASSERT_EQ(test, ec_split_assemble(sp), len);
		t = ktime_get_ns() - t;
		best = min(best, t);
	}
	/* chunk c is from shard c % 2 */
	for (i = 0; i < nsegs; i += 37) {
		char *p = page_address(pages[i * TEST_COST_SEG >> PAGE_SHIFT]);

		KUNIT_EXPECT_EQ_MSG(test, p[offset_in_page(i * TEST_COST_SEG)],
				    'a' + i % 2, "chunk %u", i);
	}

	for (j = 0; j < 2; j++)
		ceph_release_page_vector(sp->subs[j].req->r_ops[0].extent.osd_data.pages,
					 npages / 2);
	kvfree(bvecs);
	ceph_release_page_vector(pages, npages);
	kfree(sp);
	return best;
}

/*
 * A split read is assembled by the last reply's messenger worker: the
 * copy must take time in proportion to the read, not to its square, as it
 * did when each chunk's place in the data was looked for from the start.
 */
static void ec_split_assemble_cost_test(struct kunit *test)
{
	static const u32 kib[] = { 128, 512, 2048 };
	u64 ns[2][ARRAY_SIZE(kib)], limit;
	int i, j;

	for (j = 0; j < 2; j++) {
		for (i = 0; i < ARRAY_SIZE(kib); i++) {
			ns[j][i] = test_assemble_ns(test, kib[i] << 10, j);
			kunit_info(test, "%4u KiB, %4u chunks, into %s: %llu us\n",
				   kib[i], (kib[i] << 10) / TEST_COST_SEG,
				   j ? "an iov_iter" : "bvecs",
				   div_u64(ns[j][i], 1000));
		}
		/* 16 times the chunks: 16 times the time, not 256 times */
		limit = 48 * max_t(u64, ns[j][0], 1000);
		KUNIT_EXPECT_LT_MSG(test, ns[j][2], limit, "%s",
				    j ? "iov_iter" : "bvecs");
	}
}

/*
 * A client of the maps of osdmap_kunit.h with a session to every up OSD
 * that never connects: what is sent to it is dropped.  The tests play the
 * OSDs' replies through handle_reply() and new maps through
 * handle_one_map(), as the messenger would.
 */
struct test_client {
	struct ceph_client client;
	struct ceph_options opt;
};

#define TEST_POOL_REP		1
#define TEST_POOL_EC		2	/* 2+1, 4 KiB chunks */
#define TEST_POOL_EC_ZONES	3	/* 2+1 in each of the datacenters */
#define TEST_POOL_DST		4	/* a migration target */

#define TEST_CHUNK		4096
#define TEST_USER_VERSION	1234

static const struct test_osdmap client_map = {
	.epoch = 1,
	.num_pools = 4,
	.pools = {
		{ .id = TEST_POOL_REP, .v = 35, .type = CEPH_POOL_TYPE_REP,
		  .size = 3, .crush_rule = TEST_RULE_REP, .pg_num = 8,
		  .ec_data_shard_count = -1, .migration_src = -1,
		  .migration_target = -1, .migration_root = -1,
		  .lowest_migrated_pg = 8, .num_zones = 1 },
		{ .id = TEST_POOL_EC, .v = 35, .type = CEPH_POOL_TYPE_EC,
		  .size = 3, .crush_rule = TEST_RULE_EC, .pg_num = 8,
		  .flags = CEPH_POOL_FLAG_EC_OPTIMIZATIONS |
			   CEPH_POOL_FLAG_CLIENT_SPLIT_READS,
		  .stripe_width = 2 * TEST_CHUNK,
		  .nonprimary_shards = { BIT(1) },
		  .ec_data_shard_count = 2, .migration_src = -1,
		  .migration_target = -1, .migration_root = -1,
		  .lowest_migrated_pg = 8, .num_zones = 1 },
		{ .id = TEST_POOL_EC_ZONES, .v = 35, .type = CEPH_POOL_TYPE_EC,
		  .size = 6, .crush_rule = TEST_RULE_EC_ZONES, .pg_num = 8,
		  .flags = CEPH_POOL_FLAG_EC_OPTIMIZATIONS |
			   CEPH_POOL_FLAG_CLIENT_SPLIT_READS,
		  .stripe_width = 2 * TEST_CHUNK,
		  .nonprimary_shards = { BIT(1) | BIT(4) },
		  .ec_data_shard_count = 2, .migration_src = -1,
		  .migration_target = -1, .migration_root = -1,
		  .lowest_migrated_pg = 8, .num_zones = 2 },
		{ .id = TEST_POOL_DST, .v = 35, .type = CEPH_POOL_TYPE_REP,
		  .size = 3, .crush_rule = TEST_RULE_REP, .pg_num = 8,
		  .ec_data_shard_count = -1, .migration_src = -1,
		  .migration_target = -1, .migration_root = -1,
		  .lowest_migrated_pg = 8, .num_zones = 1 },
	},
};

static void test_osdc_stop(void *arg)
{
	struct ceph_osd_client *osdc = arg;

	ceph_clear_crush_locs(&osdc->client->options->crush_locs);
	ceph_osdc_stop(osdc);
}

static void test_add_sessions(struct ceph_osd_client *osdc)
{
	int o;

	verify_osdc_wrlocked(osdc);
	for (o = 0; o < osdc->osdmap->max_osd; o++) {
		if (ceph_osd_is_up(osdc->osdmap, o) &&
		    !lookup_osd(&osdc->osds, o))
			insert_osd(&osdc->osds, create_osd(osdc, o));
	}
}

/* The next map, @tm with the epoch after the client's. */
static void test_apply_map(struct kunit *test, struct ceph_osd_client *osdc,
			   const struct test_osdmap *tm)
{
	struct test_osdmap *next = ceph_kunit_osdmap_dup(test, tm);
	void *buf = kunit_kzalloc(test, TEST_OSDMAP_BUF_LEN, GFP_KERNEL);
	struct ceph_mon_client *monc = &osdc->client->monc;
	struct rb_root need_resend = RB_ROOT;
	LIST_HEAD(need_resend_linger);
	size_t len;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	next->epoch = osdc->osdmap->epoch + 1;
	len = ceph_kunit_encode_osdmap(buf, next);

	down_write(&osdc->lock);
	ret = handle_one_map(osdc, buf, buf + len, false, &need_resend,
			     &need_resend_linger);
	test_add_sessions(osdc);
	/* the next map is wanted already: nothing to ask the monitors */
	monc->subs[CEPH_SUB_OSDMAP].want = true;
	monc->subs[CEPH_SUB_OSDMAP].item.start =
	    cpu_to_le64(osdc->osdmap->epoch + 1);
	monc->subs[CEPH_SUB_OSDMAP].item.flags = CEPH_SUBSCRIBE_ONETIME;
	kick_requests(osdc, &need_resend, &need_resend_linger);
	up_write(&osdc->lock);

	KUNIT_ASSERT_EQ(test, ret, 0);
	kunit_kfree(test, buf);
	kunit_kfree(test, next);
}

static struct ceph_osd_client *test_osdc(struct kunit *test,
					 const struct test_osdmap *tm)
{
	struct test_client *tc = kunit_kzalloc(test, sizeof(*tc), GFP_KERNEL);
	struct ceph_osd_client *osdc;

	KUNIT_ASSERT_NOT_NULL(test, tc);
	tc->opt.osd_keepalive_timeout = 3600 * HZ;
	tc->opt.osd_idle_ttl = 3600 * HZ;
	tc->opt.crush_locs = RB_ROOT;
	tc->client.options = &tc->opt;
	mutex_init(&tc->client.monc.mutex);

	osdc = &tc->client.osdc;
	KUNIT_ASSERT_EQ(test, ceph_osdc_init(osdc, &tc->client), 0);
	/* no keepalives or idle session checks: nobody to talk to */
	cancel_delayed_work_sync(&osdc->timeout_work);
	cancel_delayed_work_sync(&osdc->osds_timeout_work);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, test_osdc_stop, osdc),
			0);

	test_apply_map(test, osdc, tm);
	return osdc;
}

/* The acting set of object @oid in @pool, and its PG. */
static void test_acting(struct ceph_osd_client *osdc, s64 pool,
			const char *oid, struct ceph_pg *pgid,
			struct ceph_osds *acting)
{
	struct ceph_pg_pool_info *pi = ceph_pg_pool_by_id(osdc->osdmap, pool);
	struct ceph_object_id id;
	struct ceph_object_locator oloc = { .pool = pool };
	struct ceph_osds up;
	struct ceph_pg raw;

	ceph_oid_init(&id);
	ceph_oid_printf(&id, "%s", oid);
	__ceph_object_locator_to_pg(pi, &id, &oloc, &raw);
	pgid->pool = pool;
	pgid->seed = ceph_stable_mod(raw.seed, pi->pg_num, pi->pg_num_mask);
	ceph_pg_to_up_acting_osds(osdc->osdmap, pi, &raw, &up, acting);
	ceph_oid_destroy(&id);
}

/* The byte at @off of every object in these tests */
static u8 test_byte(u64 off)
{
	return off * 7 + (off >> 12) * 31 + 1;
}

/* A read of @len bytes at @off of @oid, with its own buffer. */
static struct ceph_osd_request *test_read(struct kunit *test,
					  struct ceph_osd_client *osdc,
					  s64 pool, const char *oid,
					  int opcode, u64 off, u64 len,
					  unsigned int flags)
{
	struct ceph_osd_request *req;
	struct page **pages;

	req = ceph_osdc_alloc_request(osdc, NULL, 1, false, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	ceph_oid_printf(&req->r_base_oid, "%s", oid);
	req->r_base_oloc.pool = pool;
	req->r_flags = CEPH_OSD_FLAG_READ | flags;

	osd_req_op_extent_init(req, 0, opcode, off, len, 0, 0);
	pages = ceph_alloc_page_vector(calc_pages_for(0, len), GFP_KERNEL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	osd_req_op_extent_osd_data_pages(req, 0, pages, len, 0, false, true);
	KUNIT_ASSERT_EQ(test, ceph_osdc_alloc_messages(req, GFP_KERNEL), 0);
	return req;
}

static struct page **test_pages(struct ceph_osd_request *req, int which)
{
	struct ceph_osd_req_op *op = &req->r_ops[which];

	if (op->op == CEPH_OSD_OP_READ || op->op == CEPH_OSD_OP_SPARSE_READ)
		return op->extent.osd_data.pages;
	return op->raw_data_in.pages;
}

/* The OSD @req is linked to, -1 if homeless or done. */
static int test_osd(struct ceph_osd_request *req)
{
	return req->r_osd ? req->r_osd->o_osd : -1;
}

/* @len bytes at @off of the objects are in @pages. */
static void test_check_data(struct kunit *test, struct page **pages, u64 off,
			    u64 len)
{
	u8 *buf = kunit_kmalloc(test, len, GFP_KERNEL);
	u64 i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	ceph_copy_from_page_vector(pages, buf, 0, len);
	for (i = 0; i < len; i++) {
		if (buf[i] != test_byte(off + i)) {
			KUNIT_FAIL(test, "byte %llu is %02x, not %02x",
				   off + i, buf[i], test_byte(off + i));
			break;
		}
	}
	kunit_kfree(test, buf);
}

/* @len bytes at @off of the objects into @pages, at @at. */
static void test_fill(struct kunit *test, struct page **pages, u64 at, u64 off,
		      u64 len)
{
	while (len) {
		u32 poff = offset_in_page(at);
		u32 n = min_t(u64, len, PAGE_SIZE - poff);
		u8 *p = kmap_local_page(pages[at >> PAGE_SHIFT]);
		u32 i;

		for (i = 0; i < n; i++)
			p[poff + i] = test_byte(off + i);
		kunmap_local(p);
		at += n;
		off += n;
		len -= n;
	}
}

/*
 * Copies and zeros through a cursor over each kind of data a split read
 * can be put into, as ec_split_assemble() and ec_split_assemble_sparse()
 * make them: the bytes land at their offsets and the zeros between them,
 * and nothing outside the data is touched.
 */
#define TEST_CUR_LEN	(3 * PAGE_SIZE + 100)
#define TEST_CUR_SKIP	500	/* of the first bio_vec, done already */

static const struct {
	bool zero;
	u32 len;
} test_cur_steps[] = {
	{ false, 1000 }, { true, 3000 }, { false, 5000 },
	{ true, TEST_CUR_LEN - 9000 },
};

/* Copy and zero by test_cur_steps into the data of @osd_data. */
static void test_cur_fill(struct kunit *test,
			  const struct ceph_osd_data *osd_data)
{
	int n = calc_pages_for(0, TEST_CUR_LEN), i;
	struct page **src = test_alloc_pages(test, n);
	struct ec_split_cursor cur;
	u64 pos = 0;

	test_fill(test, src, 0, 0, TEST_CUR_LEN);
	ec_split_cursor_init(&cur, osd_data);
	for (i = 0; i < ARRAY_SIZE(test_cur_steps); i++) {
		if (test_cur_steps[i].zero)
			ec_zero_to_cursor(&cur, test_cur_steps[i].len);
		else
			ec_copy_to_cursor(&cur, src, pos,
					  test_cur_steps[i].len);
		pos += test_cur_steps[i].len;
	}
	ceph_release_page_vector(src, n);
}

/* @buf holds what test_cur_fill() put into the data. */
static void test_cur_check(struct kunit *test, const u8 *buf,
			   const char *kind)
{
	u64 pos = 0, i;
	int s;

	for (s = 0; s < ARRAY_SIZE(test_cur_steps); s++) {
		for (i = pos; i < pos + test_cur_steps[s].len; i++) {
			u8 want = test_cur_steps[s].zero ? 0 : test_byte(i);

			if (buf[i] != want) {
				KUNIT_FAIL(test, "%s: byte %llu is %02x, not %02x",
					   kind, i, buf[i], want);
				return;
			}
		}
		pos += test_cur_steps[s].len;
	}
}

/*
 * Three bio_vecs: the rest of a page from 300 bytes in, 6000 bytes over
 * two pages from 1000 bytes in, and a whole page.  @buf gets what the
 * data holds, after the first TEST_CUR_SKIP bytes.
 */
static void test_cur_bvecs_read(struct kunit *test, struct bio_vec *bvecs,
				u8 *buf)
{
	struct iov_iter it;

	iov_iter_bvec(&it, ITER_SOURCE, bvecs, 3,
		      TEST_CUR_SKIP + TEST_CUR_LEN);
	iov_iter_advance(&it, TEST_CUR_SKIP);
	KUNIT_ASSERT_EQ(test, copy_from_iter(buf, TEST_CUR_LEN, &it),
			TEST_CUR_LEN);
}

static void ec_split_cursor_test(struct kunit *test)
{
	u8 *buf = kunit_kmalloc(test, TEST_CUR_LEN, GFP_KERNEL);
	u8 *kbuf = kunit_kmalloc(test, TEST_CUR_LEN, GFP_KERNEL);
	struct kvec kv = { .iov_base = kbuf, .iov_len = TEST_CUR_LEN };
	struct ceph_osd_data d = {};
	struct bio_vec bvecs[3];
	struct page **pages;
	struct page *pg[3];
	u8 *pa, *pb, *pc;
	int kind, i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, kbuf);

	/* pages, the data 100 bytes into the first */
	pages = test_alloc_pages(test, 4);
	for (i = 0; i < 4; i++)
		memset(page_address(pages[i]), 0xa5, PAGE_SIZE);
	d.type = CEPH_OSD_DATA_TYPE_PAGES;
	d.pages = pages;
	d.length = TEST_CUR_LEN;
	d.alignment = 100;
	test_cur_fill(test, &d);
	ceph_copy_from_page_vector(pages, buf, 100, TEST_CUR_LEN);
	test_cur_check(test, buf, "pages");
	KUNIT_EXPECT_EQ(test, ((u8 *)page_address(pages[0]))[99], 0xa5);
	KUNIT_EXPECT_EQ(test, ((u8 *)page_address(pages[3]))[200], 0xa5);
	ceph_release_page_vector(pages, 4);

	/* an iov_iter over a buffer */
	memset(kbuf, 0xa5, TEST_CUR_LEN);
	memset(&d, 0, sizeof(d));
	d.type = CEPH_OSD_DATA_TYPE_ITER;
	iov_iter_kvec(&d.iter, ITER_DEST, &kv, 1, TEST_CUR_LEN);
	test_cur_fill(test, &d);
	test_cur_check(test, kbuf, "kvec iter");

	/* bio_vecs, as bvecs, a bio and an iov_iter */
	pg[0] = alloc_page(GFP_KERNEL);
	pg[1] = alloc_pages(GFP_KERNEL, 1);
	pg[2] = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, pg[0] && pg[1] && pg[2]);
	pa = page_address(pg[0]);
	pb = page_address(pg[1]);
	pc = page_address(pg[2]);
	bvec_set_page(&bvecs[0], pg[0], PAGE_SIZE - 300, 300);
	bvec_set_page(&bvecs[1], pg[1], 6000, 1000);
	bvec_set_page(&bvecs[2], pg[2], PAGE_SIZE, 0);

	for (kind = 0; kind < 3; kind++) {
		static const char * const names[] = {
			"bvecs", "bio", "bvec iter",
		};
#ifdef CONFIG_BLOCK
		struct bio bio;
#endif

		memset(pa, 0xa5, PAGE_SIZE);
		memset(pb, 0xa5, 2 * PAGE_SIZE);
		memset(pc, 0xa5, PAGE_SIZE);
		memset(&d, 0, sizeof(d));
		switch (kind) {
		case 0:
			d.type = CEPH_OSD_DATA_TYPE_BVECS;
			d.bvec_pos.bvecs = bvecs;
			d.bvec_pos.iter.bi_size = TEST_CUR_LEN;
			d.bvec_pos.iter.bi_offset = TEST_CUR_SKIP;
			break;
		case 1:
#ifdef CONFIG_BLOCK
			bio_init(&bio, NULL, bvecs, 3, REQ_OP_READ);
			bio.bi_vcnt = 3;
			bio.bi_iter.bi_size = TEST_CUR_LEN;
			bio.bi_iter.bi_offset = TEST_CUR_SKIP;
			d.type = CEPH_OSD_DATA_TYPE_BIO;
			d.bio_pos.bio = &bio;
			d.bio_pos.iter = bio.bi_iter;
			d.bio_length = TEST_CUR_LEN;
			break;
#else
			continue;
#endif
		case 2:
			d.type = CEPH_OSD_DATA_TYPE_ITER;
			iov_iter_bvec(&d.iter, ITER_DEST, bvecs, 3,
				      TEST_CUR_SKIP + TEST_CUR_LEN);
			iov_iter_advance(&d.iter, TEST_CUR_SKIP);
			break;
		}
		test_cur_fill(test, &d);
		test_cur_bvecs_read(test, bvecs, buf);
		test_cur_check(test, buf, names[kind]);
		/* before the data, between the bio_vecs, after the data */
		KUNIT_EXPECT_EQ_MSG(test, pa[300 + TEST_CUR_SKIP - 1], 0xa5,
				    "%s", names[kind]);
		KUNIT_EXPECT_EQ_MSG(test, pb[999], 0xa5, "%s", names[kind]);
		KUNIT_EXPECT_EQ_MSG(test, pb[7000], 0xa5, "%s", names[kind]);
		KUNIT_EXPECT_EQ_MSG(test,
				    pc[TEST_CUR_LEN - (PAGE_SIZE - 300 -
						       TEST_CUR_SKIP) - 6000],
				    0xa5, "%s", names[kind]);
#ifdef CONFIG_BLOCK
		if (kind == 1)
			bio_uninit(&bio);
#endif
	}
	__free_page(pg[0]);
	__free_pages(pg[1], 1);
	__free_page(pg[2]);
}

/*
 * MOSDOpReply v8 for @req into @msg's front: @result, the ops' results
 * @rvals and data lengths @lens (NULL for 0s), and a pool migration
 * redirect to watermark @wm if not NULL.  Returns the data length.
 */
static u32 test_encode_reply(struct kunit *test, struct ceph_osd_request *req,
			     struct ceph_msg *msg, int result,
			     const int *rvals, const u32 *lens,
			     const struct ceph_hobject_id *wm)
{
	void *p = msg->front.iov_base;
	void *end = p + msg->front_alloc_len;
	u32 data_len = 0;
	int i;

	ceph_encode_string(&p, end, req->r_t.target_oid.name,
			   req->r_t.target_oid.name_len);
	ceph_encode_8(&p, 1);
	ceph_encode_64(&p, req->r_t.spgid.pgid.pool);
	ceph_encode_32(&p, req->r_t.spgid.pgid.seed);
	ceph_encode_32(&p, -1);
	ceph_encode_64(&p, CEPH_OSD_FLAG_ONDISK);
	ceph_encode_32(&p, result);
	memset(p, 0, sizeof(struct ceph_eversion));	/* bad_replay_version */
	p += sizeof(struct ceph_eversion);
	ceph_encode_32(&p, req->r_osdc->osdmap->epoch);

	ceph_encode_32(&p, req->r_num_ops);
	for (i = 0; i < req->r_num_ops; i++) {
		struct ceph_osd_op *op = p;

		memset(op, 0, sizeof(*op));
		op->op = cpu_to_le16(req->r_ops[i].op);
		op->payload_len = cpu_to_le32(lens ? lens[i] : 0);
		data_len += lens ? lens[i] : 0;
		p += sizeof(*op);
	}
	ceph_encode_32(&p, req->r_attempts - 1);	/* retry_attempt */
	for (i = 0; i < req->r_num_ops; i++)
		ceph_encode_32(&p, rvals ? rvals[i] : 0);
	memset(p, 0, sizeof(struct ceph_eversion));	/* replay_version */
	p += sizeof(struct ceph_eversion);
	ceph_encode_64(&p, TEST_USER_VERSION);

	ceph_encode_8(&p, !!wm);
	if (wm) {
		void *redir, *oloc;

		ceph_encode_8(&p, 2);
		ceph_encode_8(&p, 1);
		redir = p;
		p += 4;
		ceph_encode_8(&p, 6);
		ceph_encode_8(&p, 3);
		oloc = p;
		p += 4;
		ceph_encode_64(&p, wm->pool);
		ceph_encode_32(&p, -1);			/* preferred */
		ceph_encode_32(&p, 0);			/* key */
		ceph_encode_32(&p, 0);			/* nspace */
		ceph_encode_64(&p, -1);			/* hash */
		put_unaligned_le32(p - oloc - 4, oloc);
		ceph_encode_32(&p, 0);			/* object_name */
		ceph_encode_32(&p, 0);			/* osd_instructions */
		ceph_encode_8(&p, 1);
		encode_hoid(&p, end, wm);
		put_unaligned_le32(p - redir - 4, redir);
	}
	KUNIT_ASSERT_TRUE(test, p <= end);

	msg->front.iov_len = p - msg->front.iov_base;
	msg->hdr.front_len = cpu_to_le32(msg->front.iov_len);
	msg->hdr.data_len = cpu_to_le32(data_len);
	msg->hdr.tid = cpu_to_le64(req->r_tid);
	msg->hdr.version = cpu_to_le16(8);
	msg->hdr.src.num = cpu_to_le64(req->r_osd->o_osd);
	return data_len;
}

/*
 * The reply of @req's OSD, its data in the request's buffers already as
 * the messenger leaves it.  @req may be gone when this returns, unless the
 * caller holds a reference.
 */
static void test_reply(struct kunit *test, struct ceph_osd_request *req,
		       int result, const int *rvals, const u32 *lens,
		       const struct ceph_hobject_id *wm)
{
	struct ceph_osd *osd = req->r_osd;
	struct ceph_msg *msg;

	KUNIT_ASSERT_NOT_NULL(test, osd);
	KUNIT_ASSERT_FALSE(test, osd_homeless(osd));
	msg = ceph_msg_get(req->r_reply);
	test_encode_reply(test, req, msg, result, rvals, lens, wm);
	handle_reply(osd, msg);
	ceph_msg_put(msg);
}

/* A whole read's reply with the objects' bytes. */
static void test_read_reply(struct kunit *test, struct ceph_osd_request *req)
{
	struct ceph_osd_req_op *op = &req->r_ops[0];
	u32 len = op->extent.length;

	test_fill(test, op->extent.osd_data.pages, 0, op->extent.offset, len);
	test_reply(test, req, 0, NULL, &len, NULL);
}

/* Fail the sub-reads of cancelled split reads that are still out. */
static void test_drain(struct kunit *test, struct ceph_osd_client *osdc)
{
	int i;

	for (i = 0; i < 64; i++) {
		struct ceph_osd_request *req = NULL;
		struct rb_node *n, *m;

		down_read(&osdc->lock);
		for (n = rb_first(&osdc->osds); n && !req; n = rb_next(n)) {
			struct ceph_osd *osd = rb_entry(n, struct ceph_osd,
							o_node);

			for (m = rb_first(&osd->o_requests); m && !req;
			     m = rb_next(m)) {
				req = rb_entry(m, struct ceph_osd_request,
					       r_node);
				if (req->r_callback != ec_split_sub_cb)
					req = NULL;
			}
		}
		if (req)
			ceph_osdc_get_request(req);
		up_read(&osdc->lock);
		if (!req)
			return;

		test_reply(test, req, -EIO, NULL, NULL, NULL);
		ceph_osdc_put_request(req);
	}
	KUNIT_FAIL(test, "sub-reads left in flight");
}

/*
 * Done with @req, whether or not it completed: cancelled, and a split
 * read's sub-reads answered before the reference goes.
 */
static void test_put(struct kunit *test, struct ceph_osd_request *req)
{
	ceph_osdc_cancel_request(req);
	test_drain(test, req->r_osdc);
	ceph_osdc_put_request(req);
}

/*
 * As in Objecter (pg_pool_t::allows_nonprimary_reads()), no direct reads
 * from a pool that is a tier, has tiers or has a dedup tier.
 */
static void direct_read_tier_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i;

	for (i = 0; i < 3; i++) {
		tm->pools[1].tier_of = i == 0 ? TEST_POOL_REP : 0;
		tm->pools[1].tier = i == 1 ? TEST_POOL_DST : 0;
		tm->pools[1].dedup_tier = i == 2 ? TEST_POOL_DST : 0;
		test_apply_map(test, osdc, tm);

		test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
		req = test_read(test, osdc, TEST_POOL_EC, "obj",
				CEPH_OSD_OP_READ, TEST_CHUNK, 1000,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		KUNIT_EXPECT_EQ_MSG(test, test_osd(req), acting.primary,
				    "case %d", i);
		KUNIT_EXPECT_FALSE(test,
				   req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
		test_put(test, req);
	}
}

/* Direct reads go to the shard's OSD, everything else to the primary. */
static void direct_read_target_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int shard;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	for (shard = 0; shard < 2; shard++) {
		req = test_read(test, osdc, TEST_POOL_EC, "obj",
				CEPH_OSD_OP_READ, shard * TEST_CHUNK + 100,
				1000, CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		KUNIT_EXPECT_EQ(test, test_osd(req), acting.osds[shard]);
		KUNIT_EXPECT_EQ(test, req->r_t.spgid.shard, shard);
		KUNIT_EXPECT_TRUE(test, req->r_flags &
					CEPH_OSD_FLAG_EC_DIRECT_READ);
		test_read_reply(test, req);
		KUNIT_EXPECT_EQ(test, req->r_result, 1000);
		test_check_data(test, test_pages(req, 0),
				shard * TEST_CHUNK + 100, 1000);
		test_put(test, req);
	}

	/* without read_from_replica: the primary */
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			TEST_CHUNK, 1000, 0);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	KUNIT_EXPECT_FALSE(test, req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
	test_put(test, req);

	/* a shard with no OSD: the primary */
	tm->down = BIT(acting.osds[1]);
	test_apply_map(test, osdc, tm);
	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	KUNIT_ASSERT_EQ(test, acting.osds[1], CRUSH_ITEM_NONE);
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			TEST_CHUNK, 1000, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	KUNIT_EXPECT_FALSE(test, req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
	test_put(test, req);
}

/*
 * A localized read of a pool over zones reads in the client's zone
 * only: with the shard's OSD there missing, it goes to the primary, not to
 * the shard's copy in the other zone.
 */
static void localize_zone_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_options *opt = osdc->client->options;
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	char loc[] = "datacenter:dc1";
	int local;

	KUNIT_ASSERT_EQ(test, ceph_parse_crush_location(loc, &opt->crush_locs),
			0);
	test_acting(osdc, TEST_POOL_EC_ZONES, "obj", &pgid, &acting);
	local = acting.osds[0] >= 6 ? 0 : 3;	/* dc1 holds osd.6..11 */

	req = test_read(test, osdc, TEST_POOL_EC_ZONES, "obj",
			CEPH_OSD_OP_READ, TEST_CHUNK, 1000,
			CEPH_OSD_FLAG_LOCALIZE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.osds[local + 1]);
	KUNIT_EXPECT_TRUE(test, req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
	test_put(test, req);

	/* split: every shard from the local zone */
	req = test_read(test, osdc, TEST_POOL_EC_ZONES, "obj",
			CEPH_OSD_OP_READ, 0, 2 * TEST_CHUNK,
			CEPH_OSD_FLAG_LOCALIZE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_NOT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, test_osd(req->r_ec_split->subs[0].req),
			acting.osds[local]);
	KUNIT_EXPECT_EQ(test, test_osd(req->r_ec_split->subs[1].req),
			acting.osds[local + 1]);
	test_put(test, req);

	/* the local copy of shard 1 down: the primary, not the other zone */
	tm->down = BIT(acting.osds[local + 1]);
	test_apply_map(test, osdc, tm);
	test_acting(osdc, TEST_POOL_EC_ZONES, "obj", &pgid, &acting);
	KUNIT_ASSERT_EQ(test, acting.osds[local + 1], CRUSH_ITEM_NONE);
	req = test_read(test, osdc, TEST_POOL_EC_ZONES, "obj",
			CEPH_OSD_OP_READ, TEST_CHUNK, 1000,
			CEPH_OSD_FLAG_LOCALIZE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	KUNIT_EXPECT_FALSE(test, req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
	test_put(test, req);

	/* and a split read that needs it goes to the primary too */
	req = test_read(test, osdc, TEST_POOL_EC_ZONES, "obj",
			CEPH_OSD_OP_READ, 0, 2 * TEST_CHUNK,
			CEPH_OSD_FLAG_LOCALIZE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	test_put(test, req);
}

/* Balanced reads of a pool over zones use both zones. */
static void balance_zones_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	bool seen[2] = {};
	int i;

	test_acting(osdc, TEST_POOL_EC_ZONES, "obj", &pgid, &acting);
	for (i = 0; i < 64 && !(seen[0] && seen[1]); i++) {
		req = test_read(test, osdc, TEST_POOL_EC_ZONES, "obj",
				CEPH_OSD_OP_READ, TEST_CHUNK, 1000,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		if (test_osd(req) == acting.osds[1])
			seen[0] = true;
		else if (test_osd(req) == acting.osds[4])
			seen[1] = true;
		else
			KUNIT_FAIL(test, "read of shard 1 sent to osd%d",
				   test_osd(req));
		test_put(test, req);
	}
	KUNIT_EXPECT_TRUE(test, seen[0] && seen[1]);
}

/*
 * A single-chunk direct read whose PG changes goes to the primary, as
 * Objecter redrives it, rather than to a newly chosen shard.
 */
static void direct_read_pg_change_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			TEST_CHUNK, 1000, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_EQ(test, test_osd(req), acting.osds[1]);

	/* the parity shard's OSD goes down; shard 1's stays */
	tm->down = BIT(acting.osds[2]);
	test_apply_map(test, osdc, tm);
	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 2);
	KUNIT_EXPECT_FALSE(test, req->r_flags &
				 (CEPH_OSD_FLAG_EC_DIRECT_READ |
				  CEPH_OSD_FLAG_BALANCE_READS));
	test_read_reply(test, req);
	KUNIT_EXPECT_EQ(test, req->r_result, 1000);
	test_put(test, req);
}

/*
 * A direct read is resent when its PG starts a new interval although its
 * OSD stays: the shard's OSD drops a direct read of an earlier interval
 * (PG::can_discard_op()), so it is checked as a linger request is.
 */
static void test_interval_resend(struct kunit *test, const char *what,
				 void (*change)(struct test_osdmap *tm,
						u32 seed))
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			TEST_CHUNK, 1000, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_EQ(test, test_osd(req), acting.osds[1]);

	change(tm, pgid.seed);
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_EQ_MSG(test, req->r_attempts, 2, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, test_osd(req), acting.primary, "%s", what);
	test_put(test, req);
}

static void test_change_min_size(struct test_osdmap *tm, u32 seed)
{
	tm->pools[1].min_size = 3;
}

/* TEST_POOL_EC starts migrating to TEST_POOL_DST, PG @seed first */
static void test_change_pg_migrating(struct test_osdmap *tm, u32 seed)
{
	tm->pools[1].migration_target = TEST_POOL_DST;
	tm->pools[1].num_migrating_pgs = 1;
	tm->pools[1].migrating_pgs[0] = seed;
	tm->pools[3].migration_src = TEST_POOL_EC;
	tm->pools[3].migration_root = TEST_POOL_EC;
}

/* ... with another PG first */
static void test_change_pool_migrating(struct test_osdmap *tm, u32 seed)
{
	test_change_pg_migrating(tm, (seed + 1) % 8);
}

/* the PGs of pool @i must span two CRUSH buckets of type 8 from now on */
static void test_set_peering_crush(struct test_osdmap *tm, int i)
{
	static const u32 pc[4] = { 2, 2, 8, CRUSH_ITEM_NONE };

	memcpy(tm->pools[i].peering_crush, pc, sizeof(pc));
}

static void test_change_peering_crush(struct test_osdmap *tm, u32 seed)
{
	test_set_peering_crush(tm, 1);
}

/*
 * The osdmap's STRETCH_ZONES flag starts a new interval for a stretch
 * pool, whose PGs peer over CRUSH buckets, and for no other: a direct read
 * is resent for the one and not for the other.
 */
static void stretch_zones_interval_test(struct kunit *test)
{
	int stretch;

	for (stretch = 0; stretch < 2; stretch++) {
		struct test_osdmap *tm = ceph_kunit_osdmap_dup(test,
							       &client_map);
		struct ceph_osd_client *osdc;
		struct ceph_osd_request *req;
		struct ceph_osds acting;
		struct ceph_pg pgid;

		if (stretch)
			test_set_peering_crush(tm, 1);
		else
			tm->pools[1].peering_crush_unset = true;
		osdc = test_osdc(test, tm);
		test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
		req = test_read(test, osdc, TEST_POOL_EC, "obj",
				CEPH_OSD_OP_READ, TEST_CHUNK, 1000,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		KUNIT_ASSERT_EQ(test, test_osd(req), acting.osds[1]);

		tm->flags |= CEPH_OSDMAP_STRETCH_ZONES;
		test_apply_map(test, osdc, tm);
		KUNIT_EXPECT_EQ_MSG(test, req->r_attempts, stretch ? 2 : 1,
				    "stretch pool %d", stretch);
		test_put(test, req);
	}
}

static void direct_read_interval_test(struct kunit *test)
{
	test_interval_resend(test, "min_size", test_change_min_size);
	test_interval_resend(test, "peering_crush",
			     test_change_peering_crush);
}

static void test_change_rep_min_size(struct test_osdmap *tm, u32 seed)
{
	tm->pools[0].min_size = 1;
}

static void test_change_rep_peering_crush(struct test_osdmap *tm, u32 seed)
{
	test_set_peering_crush(tm, 0);
}

/*
 * A read sent to a replica is resent when its PG starts a new interval
 * although its OSDs stay: the replica drops a read of an earlier interval
 * (PG::can_discard_op()).  The primary doesn't, and a read sent to it
 * stays where it is.
 */
static void test_replica_interval_resend(struct kunit *test, const char *what,
					 void (*change)(struct test_osdmap *tm,
							u32 seed))
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req = NULL, *preq;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i;

	test_acting(osdc, TEST_POOL_REP, "obj", &pgid, &acting);
	/* the read goes to a random replica, the primary some of the time */
	for (i = 0; i < 64; i++) {
		req = test_read(test, osdc, TEST_POOL_REP, "obj",
				CEPH_OSD_OP_READ, 0, 1000,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		if (req->r_t.used_replica)
			break;
		test_put(test, req);
		req = NULL;
	}
	KUNIT_ASSERT_NOT_NULL(test, req);
	preq = test_read(test, osdc, TEST_POOL_REP, "obj", CEPH_OSD_OP_READ,
			 0, 1000, 0);
	ceph_osdc_start_request(osdc, preq);
	KUNIT_ASSERT_EQ(test, test_osd(preq), acting.primary);

	change(tm, pgid.seed);
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_EQ_MSG(test, req->r_attempts, 2, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, preq->r_attempts, 1, "%s", what);
	test_put(test, preq);
	test_put(test, req);
}

/*
 * As in Objecter, no reads from replicas either for a pool that is a tier,
 * has tiers or has a dedup tier: the request loses its balance flag and
 * goes to the primary.  A plain pool's reads do go to replicas.
 */
static void replica_read_tier_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i, j, replicas;

	for (i = 0; i < 4; i++) {
		tm->pools[0].tier_of = i == 0 ? TEST_POOL_EC : 0;
		tm->pools[0].tier = i == 1 ? TEST_POOL_DST : 0;
		tm->pools[0].dedup_tier = i == 2 ? TEST_POOL_DST : 0;
		test_apply_map(test, osdc, tm);

		test_acting(osdc, TEST_POOL_REP, "obj", &pgid, &acting);
		replicas = 0;
		for (j = 0; j < 64; j++) {
			req = test_read(test, osdc, TEST_POOL_REP, "obj",
					CEPH_OSD_OP_READ, 0, 1000,
					CEPH_OSD_FLAG_BALANCE_READS);
			ceph_osdc_start_request(osdc, req);
			if (test_osd(req) != acting.primary)
				replicas++;
			KUNIT_EXPECT_EQ_MSG(test, i < 3,
					    !(req->r_flags &
					      CEPH_OSD_FLAG_BALANCE_READS),
					    "case %d", i);
			test_put(test, req);
		}
		if (i < 3)
			KUNIT_EXPECT_EQ_MSG(test, replicas, 0, "case %d", i);
		else
			KUNIT_EXPECT_GT(test, replicas, 0);
	}
}

static void replica_read_interval_test(struct kunit *test)
{
	test_replica_interval_resend(test, "min_size",
				     test_change_rep_min_size);
}

static void replica_read_peering_crush_test(struct kunit *test)
{
	test_replica_interval_resend(test, "peering_crush",
				     test_change_rep_peering_crush);
}

static void direct_read_migrating_test(struct kunit *test)
{
	test_interval_resend(test, "pg_migrating", test_change_pg_migrating);
	test_interval_resend(test, "pool_pgs_migrating",
			     test_change_pool_migrating);
}

/*
 * The sub-reads of a split read whose PG starts a new interval fail with
 * -EAGAIN, as one-shot requests, and the read goes to the primary.  Before,
 * they waited for replies that the shards would never send.
 */
static void split_read_interval_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ, 0,
			3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_NOT_NULL(test, req->r_ec_split);

	tm->pools[1].min_size = 3;
	test_apply_map(test, osdc, tm);
	flush_workqueue(osdc->completion_wq);
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	if (test_osd(req) == acting.primary) {
		test_read_reply(test, req);
		KUNIT_EXPECT_EQ(test, req->r_result, 3 * TEST_CHUNK);
		test_check_data(test, test_pages(req, 0), 0, 3 * TEST_CHUNK);
	}
	test_put(test, req);
}

/* The request that registers @lreq now, and its tid */
static u64 test_linger_tid(struct ceph_osd_linger_request *lreq)
{
	struct ceph_osd_request *req;
	u64 tid = 0;

	mutex_lock(&lreq->lock);
	req = list_first_entry_or_null(&lreq->osd_reqs,
				       struct ceph_osd_request,
				       r_private_item);
	if (req)
		tid = req->r_tid;
	mutex_unlock(&lreq->lock);
	return tid;
}

static struct ceph_osd_linger_request *
test_watch(struct kunit *test, struct ceph_osd_client *osdc, s64 pool,
	   const char *oid)
{
	struct ceph_osd_linger_request *lreq = linger_alloc(osdc);

	KUNIT_ASSERT_NOT_NULL(test, lreq);
	lreq->is_watch = true;
	ceph_oid_printf(&lreq->t.base_oid, "%s", oid);
	lreq->t.base_oloc.pool = pool;
	lreq->t.flags = CEPH_OSD_FLAG_WRITE;
	ktime_get_real_ts64(&lreq->mtime);
	linger_submit(lreq);
	return lreq;
}

static void test_unwatch(struct ceph_osd_linger_request *lreq)
{
	linger_cancel(lreq);
	linger_put(lreq);
}

/*
 * Enabling EC optimizations on a pool starts a new interval
 * (PastIntervals::is_new_interval()): watches are sent again.
 */
static void ec_optimizations_interval_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc;
	struct ceph_osd_linger_request *lreq;
	u64 tid;

	tm->pools[1].flags = 0;
	tm->pools[1].nonprimary_shards[0] = 0;
	osdc = test_osdc(test, tm);
	lreq = test_watch(test, osdc, TEST_POOL_EC, "obj");
	tid = test_linger_tid(lreq);
	KUNIT_ASSERT_NE(test, tid, 0);

	/* an unrelated change keeps it */
	tm->pools[0].min_size = 1;
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_EQ(test, test_linger_tid(lreq), tid);

	tm->pools[1].flags = CEPH_POOL_FLAG_EC_OPTIMIZATIONS;
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_GT(test, test_linger_tid(lreq), tid);
	test_unwatch(lreq);
}

/* Sub-read @i's bytes of the read into its buffer: its length. */
static u32 test_fill_sub(struct kunit *test, struct ceph_ec_split *sp, int i)
{
	struct ceph_osd_req_op *op = &sp->req->r_ops[0];
	struct page **pages = sp->subs[i].req->r_ops[0].extent.osd_data.pages;
	u64 off = op->extent.offset, end = off + op->extent.length, c, r;
	u32 n = 0, raw = 0;

	for (c = div_u64(off, sp->chunk); c * sp->chunk < end; c++) {
		r = c;
		raw = do_div(r, sp->k);
		if (sp->raw_sub[raw] == i)
			break;
	}
	for (c = div_u64(off, sp->chunk); c * sp->chunk < end; c++) {
		u64 s = max(off, c * sp->chunk);
		u64 e = min(end, (c + 1) * sp->chunk);

		r = c;
		if (do_div(r, sp->k) != raw)
			continue;
		test_fill(test, pages, n, s, e - s);
		n += e - s;
	}
	return n;
}

/*
 * Sub-read @i's reply: up to @max_len bytes of its data, and version 5 for
 * every shard but its own at 4 if it is @stale.
 */
static void test_sub_reply(struct kunit *test, struct ceph_ec_split *sp,
			   int i, int stale, u32 max_len)
{
	struct ec_split_sub *sub = &sp->subs[i];
	struct ceph_osd_request *sreq = sub->req;
	int last = sreq->r_num_ops - 1;
	int rvals[2] = {}, vers[6][3], s;
	u32 lens[2] = {};

	for (s = 0; s < 6; s++) {
		vers[s][0] = s;
		vers[s][1] = s == stale && s == sub->shard ? 4 : 5;
		vers[s][2] = 1;
	}
	if (sub->len)
		lens[0] = min(test_fill_sub(test, sp, i), max_len);
	test_set_versions(test, sub, sub->shard, vers, 6, false);
	lens[last] = sreq->r_ops[last].outdata_len;
	test_reply(test, sreq, 0, rvals, lens, NULL);
}

/* Sub-read @i fails with @result, an op too if -EOPNOTSUPP. */
static void test_sub_error(struct kunit *test, struct ceph_ec_split *sp,
			   int i, int result)
{
	struct ceph_osd_request *sreq = sp->subs[i].req;
	int rvals[2] = {};

	if (result == -EOPNOTSUPP)
		rvals[sreq->r_num_ops - 1] = result;
	test_reply(test, sreq, result, rvals, NULL, NULL);
}

/* Every sub-read's reply, agreeing on the versions unless @stale. */
static void test_split_replies(struct kunit *test,
			       struct ceph_osd_request *req, int stale)
{
	struct ceph_ec_split *sp = req->r_ec_split;
	int i, n;

	KUNIT_ASSERT_NOT_NULL(test, sp);
	n = sp->num_subs;
	for (i = 0; i < n; i++)
		test_sub_reply(test, sp, i, stale, U32_MAX);
}

/* A read over chunks 0-3 of "obj": split between data shards 0 and 1 */
static struct ceph_osd_request *test_split_read(struct kunit *test,
						struct ceph_osd_client *osdc,
						int opcode)
{
	struct ceph_osd_request *req;

	req = test_read(test, osdc, TEST_POOL_EC, "obj", opcode, 100,
			3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_NOT_NULL(test, req->r_ec_split);
	return req;
}

static void split_read_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	KUNIT_ASSERT_EQ(test, sp->num_subs, 2);
	for (i = 0; i < 2; i++) {
		struct ceph_osd_request *sreq = sp->subs[i].req;

		KUNIT_EXPECT_EQ(test, sp->subs[i].shard, i);
		KUNIT_EXPECT_EQ(test, sp->subs[i].len,
				ec_shard_bytes(100, 3 * TEST_CHUNK, TEST_CHUNK,
					       2, i));
		KUNIT_EXPECT_EQ(test, test_osd(sreq), acting.osds[i]);
		KUNIT_EXPECT_EQ(test, sreq->r_t.spgid.shard, i);
		KUNIT_EXPECT_TRUE(test, sreq->r_flags &
					CEPH_OSD_FLAG_FORCE_OSD);
		KUNIT_EXPECT_EQ(test, sreq->r_ops[1].op,
				CEPH_OSD_OP_GET_INTERNAL_VERSIONS_V2);
	}

	test_split_replies(test, req, -1);
	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, req->r_result, 3 * TEST_CHUNK);
	KUNIT_EXPECT_EQ(test, req->r_ops[0].outdata_len, 3 * TEST_CHUNK);
	test_check_data(test, test_pages(req, 0), 100, 3 * TEST_CHUNK);
	test_put(test, req);
}

/*
 * A shard read before a write that the others saw: the read goes to the
 * primary.  The versions are only compared when the split knows how many
 * sub-reads it has.
 */
static void split_read_mismatch_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	test_split_replies(test, req, 1);
	KUNIT_EXPECT_FALSE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	KUNIT_EXPECT_FALSE(test, req->r_flags & CEPH_OSD_FLAG_BALANCE_READS);
	if (test_osd(req) == acting.primary) {
		test_read_reply(test, req);
		KUNIT_EXPECT_EQ(test, req->r_result, 3 * TEST_CHUNK);
		test_check_data(test, test_pages(req, 0), 100,
				3 * TEST_CHUNK);
	}
	test_put(test, req);
}

/* Every shard without the object: -ENOENT without asking the primary */
static void split_read_enoent_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_error(test, sp, 0, -ENOENT);
	test_sub_error(test, sp, 1, -ENOENT);
	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_EQ(test, req->r_result, -ENOENT);
	KUNIT_EXPECT_EQ(test, req->r_ops[0].rval, -ENOENT);
	test_put(test, req);
}

/* Sub-read @i's data if @result is 0, else its error */
static void test_sub_answer(struct kunit *test, struct ceph_ec_split *sp,
			    int i, int result)
{
	if (result)
		test_sub_error(test, sp, i, result);
	else
		test_sub_reply(test, sp, i, -1, U32_MAX);
}

/* One shard's error, -ENOENT among them, sends the read to the primary. */
static void split_read_error_test(struct kunit *test)
{
	static const int errs[][2] = {
		{ 0, -EAGAIN }, { -EIO, 0 }, { -ENOENT, 0 }, { 0, -EOVERFLOW },
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	for (i = 0; i < ARRAY_SIZE(errs); i++) {
		struct ceph_osd_request *req;
		struct ceph_ec_split *sp;

		req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
		sp = req->r_ec_split;
		KUNIT_ASSERT_NOT_NULL(test, sp);
		test_sub_answer(test, sp, 0, errs[i][0]);
		test_sub_answer(test, sp, 1, errs[i][1]);
		KUNIT_EXPECT_EQ_MSG(test, test_osd(req), acting.primary,
				    "errors %d %d", errs[i][0], errs[i][1]);
		if (test_osd(req) == acting.primary) {
			test_read_reply(test, req);
			KUNIT_EXPECT_EQ(test, req->r_result, 3 * TEST_CHUNK);
		}
		test_put(test, req);
	}
	KUNIT_EXPECT_FALSE(test, READ_ONCE(osdc->ec_split_v2_unsupported));
}

/*
 * Only GET_INTERNAL_VERSIONS_V2 failing with -EOPNOTSUPP shows an OSD
 * without it; the read op failing so leaves the client on V2.
 */
static void split_read_opnotsupp_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int rvals[2] = { -EOPNOTSUPP };

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_reply(test, sp->subs[0].req, -EOPNOTSUPP, rvals, NULL, NULL);
	test_sub_error(test, sp, 1, -EIO);
	KUNIT_EXPECT_FALSE(test, osdc->ec_split_v2_unsupported);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	test_put(test, req);
}

/*
 * Fail sub-read @i of @sp from the completion workqueue, as libceph fails
 * requests itself, while the caller holds osdc->lock for write as
 * ceph_osdc_cancel_request() does.  Give the completion time to go as far
 * as it can without osdc->lock.
 */
static void test_sub_fail_locked(struct ceph_ec_split *sp, int i, int err)
{
	struct ceph_osd_request *sreq = sp->subs[i].req;
	struct ceph_osd *osd = sreq->r_osd;
	struct ceph_osd_request *req = sp->req;

	verify_osdc_wrlocked(req->r_osdc);
	mutex_lock(&osd->lock);
	complete_request(sreq, err);
	mutex_unlock(&osd->lock);
	wait_for_completion_timeout(&req->r_completion, HZ / 2);
}

/*
 * A split read cancelled while its last sub-read fails: once
 * ceph_osdc_cancel_request() returns, the read must not go on to the
 * primary.
 */
static void split_read_cancel_fallback_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_error(test, sp, 0, -EIO);

	down_write(&osdc->lock);
	test_sub_fail_locked(sp, 1, -EIO);
	if (req->r_osd)
		cancel_request(req);
	else if (req->r_ec_split)
		ec_split_cancel(req);
	up_write(&osdc->lock);
	flush_workqueue(osdc->completion_wq);

	KUNIT_EXPECT_EQ(test, test_osd(req), -1);
	test_put(test, req);
}

/*
 * A split read cancelled as its last sub-read completes it: between
 * ceph_osdc_cancel_request() finding the split and ec_split_cancel()
 * using it, the completion must not clear and free it.
 */
static void split_read_cancel_complete_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_error(test, sp, 0, -ENOENT);

	down_write(&osdc->lock);
	KUNIT_EXPECT_PTR_EQ(test, req->r_ec_split, sp);
	test_sub_fail_locked(sp, 1, -ENOENT);
	KUNIT_EXPECT_PTR_EQ(test, req->r_ec_split, sp);
	if (req->r_ec_split == sp)
		ec_split_cancel(req);
	up_write(&osdc->lock);
	flush_workqueue(osdc->completion_wq);

	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	test_put(test, req);
}

static void test_count_cb(struct ceph_osd_request *req)
{
	(*(int *)req->r_priv)++;
}

/* A split read cancelled while its sub-reads are out. */
static void split_read_cancel_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	int calls = 0;

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			100, 3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	req->r_callback = test_count_cb;
	req->r_priv = &calls;
	ceph_osdc_start_request(osdc, req);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);

	test_sub_reply(test, sp, 0, -1, U32_MAX);
	/* the sub-read that is still out is cancelled with it */
	ceph_osdc_cancel_request(req);
	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, calls, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&osdc->num_requests), 0);
	ceph_osdc_put_request(req);
}

/*
 * Reads are split, and single-chunk reads are direct, while the pool takes
 * part in a migration as at any other time.
 */
static void split_read_migration_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc;
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	tm->pools[1].migration_target = TEST_POOL_DST;
	tm->pools[3].migration_src = TEST_POOL_EC;
	tm->pools[3].migration_root = TEST_POOL_EC;
	osdc = test_osdc(test, tm);
	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			100, 3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_NOT_NULL(test, req->r_ec_split);
	test_put(test, req);

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			TEST_CHUNK, 1000, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.osds[1]);
	test_put(test, req);
}

/*
 * A read without the read_from_replica flags is never direct or split, so
 * its reply carries the object's version, which callers that need it rely
 * on; a split read has none.
 */
static void version_read_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			100, 3 * TEST_CHUNK, 0);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	test_read_reply(test, req);
	KUNIT_EXPECT_EQ(test, req->r_version, TEST_USER_VERSION);
	test_put(test, req);

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	test_split_replies(test, req, -1);
	KUNIT_EXPECT_EQ(test, req->r_version, 0);
	test_put(test, req);
}

/*
 * The reply to @req with @wire_len bytes of @wire as its data, received as
 * the messengers receive a reply with sparse reads: the front first, then
 * the data through osd_sparse_read(), the bytes of an extent or a plain op
 * as many as cursor->sr_resid says (read_partial_sparse_msg_extent() of v1,
 * process_v2_sparse_read()), then the dispatch.
 */
static int test_receive_data(struct kunit *test, struct ceph_osd_request *req,
			     const u32 *lens, const void *wire, int wire_len,
			     struct ceph_msg **msgp, int *posp)
{
	struct ceph_osd *osd = req->r_osd;
	struct ceph_msg_data_cursor cursor;
	struct ceph_msg_header hdr;
	struct ceph_msg *msg;
	int skip = 0, pos = 0, ret;

	KUNIT_ASSERT_NOT_NULL(test, osd);
	KUNIT_ASSERT_EQ(test, test_encode_reply(test, req, req->r_reply, 0,
						NULL, lens, NULL),
			wire_len);
	hdr = req->r_reply->hdr;
	msg = get_reply(&osd->o_con, &hdr, &skip);
	KUNIT_ASSERT_PTR_EQ(test, msg, req->r_reply);
	KUNIT_ASSERT_NE(test, msg->sparse_read_total, 0);

	osd->o_con.in_msg = msg;
	ceph_msg_data_cursor_init(&cursor, msg, msg->sparse_read_total);
	for (;;) {
		char *buf = NULL;

		ret = osd->o_con.ops->sparse_read(&osd->o_con, &cursor, &buf);
		if (ret <= 0 || pos + ret > wire_len)
			break;

		if (buf) {
			memcpy(buf, wire + pos, ret);
			pos += ret;
			continue;
		}
		/* messenger v1 and v2 (crc) read as much as sr_resid says */
		KUNIT_EXPECT_EQ(test, cursor.sr_resid, ret);
		while (cursor.sr_resid > 0) {
			size_t off, len;
			struct page *page = ceph_msg_data_next(&cursor, &off,
							       &len);

			len = min_t(size_t, len, cursor.sr_resid);
			memcpy_to_page(page, off, wire + pos, len);
			ceph_msg_data_advance(&cursor, len);
			pos += len;
			cursor.sr_resid -= len;
		}
	}
	osd->o_con.in_msg = NULL;
	*msgp = msg;
	*posp = pos;
	return ret;
}

static void test_receive(struct kunit *test, struct ceph_osd_request *req,
			 const u32 *lens, const void *wire, int wire_len)
{
	struct ceph_osd *osd = req->r_osd;
	struct ceph_msg *msg;
	int pos;

	KUNIT_EXPECT_EQ(test, test_receive_data(test, req, lens, wire,
						wire_len, &msg, &pos), 0);
	KUNIT_EXPECT_EQ(test, pos, wire_len);
	handle_reply(osd, msg);
	ceph_msg_put(msg);
}

/* A sparse read's reply data: extents @ext and their bytes of the objects */
static int test_sparse_wire(void *buf, const struct ceph_sparse_extent *ext,
			    int n)
{
	void *p = buf;
	u32 len = 0;
	int i;

	ceph_encode_32(&p, n);
	for (i = 0; i < n; i++) {
		ceph_encode_64(&p, ext[i].off);
		ceph_encode_64(&p, ext[i].len);
		len += ext[i].len;
	}
	ceph_encode_32(&p, len);
	for (i = 0; i < n; i++) {
		u64 j;

		for (j = 0; j < ext[i].len; j++)
			ceph_encode_8(&p, test_byte(ext[i].off + j));
	}
	return p - buf;
}

/* @pages hold extents @ext of the objects from @off, zeros in between. */
static void test_check_sparse(struct kunit *test, struct page **pages,
			      u64 off, const struct ceph_sparse_extent *ext,
			      int n)
{
	u64 end = ext[n - 1].off + ext[n - 1].len, pos;
	u8 *buf = kunit_kmalloc(test, end - off, GFP_KERNEL);
	int i = 0;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	ceph_copy_from_page_vector(pages, buf, 0, end - off);
	for (pos = off; pos < end; pos++) {
		u8 want = 0;

		if (pos >= ext[i].off + ext[i].len)
			i++;
		if (pos >= ext[i].off)
			want = test_byte(pos);
		if (buf[pos - off] != want) {
			KUNIT_FAIL(test, "byte %llu is %02x, not %02x", pos,
				   buf[pos - off], want);
			break;
		}
	}
	kunit_kfree(test, buf);
}

/*
 * A sparse read's extents and data, with holes zeroed.  The data length
 * state of the reply parser runs on into the data state: nothing may sit
 * between the two.
 */
static void sparse_read_receive_test(struct kunit *test)
{
	static const struct ceph_sparse_extent ext[] = {
		{ TEST_CHUNK, TEST_CHUNK }, { 3 * TEST_CHUNK, 2048 },
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	void *wire = kunit_kzalloc(test, 4 * TEST_CHUNK, GFP_KERNEL);
	struct ceph_osd_request *req;
	struct ceph_osd_req_op *op;
	u32 len;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, wire);
	req = test_read(test, osdc, TEST_POOL_REP, "obj",
			CEPH_OSD_OP_SPARSE_READ, 0, 4 * TEST_CHUNK, 0);
	op = &req->r_ops[0];
	KUNIT_ASSERT_EQ(test, ceph_alloc_sparse_ext_map(op, 16), 0);
	ceph_osdc_start_request(osdc, req);

	len = test_sparse_wire(wire, ext, ARRAY_SIZE(ext));
	test_receive(test, req, &len, wire, len);
	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_EQ(test, req->r_result, len);
	KUNIT_ASSERT_EQ(test, op->extent.sparse_ext_cnt, ARRAY_SIZE(ext));
	for (i = 0; i < ARRAY_SIZE(ext); i++) {
		KUNIT_EXPECT_EQ(test, op->extent.sparse_ext[i].off, ext[i].off);
		KUNIT_EXPECT_EQ(test, op->extent.sparse_ext[i].len, ext[i].len);
	}
	test_check_sparse(test, test_pages(req, 0), 0, ext, ARRAY_SIZE(ext));
	test_put(test, req);

	/* no extents at all */
	req = test_read(test, osdc, TEST_POOL_REP, "obj",
			CEPH_OSD_OP_SPARSE_READ, 0, 4 * TEST_CHUNK, 0);
	op = &req->r_ops[0];
	KUNIT_ASSERT_EQ(test, ceph_alloc_sparse_ext_map(op, 16), 0);
	ceph_osdc_start_request(osdc, req);
	len = test_sparse_wire(wire, ext, 0);
	test_receive(test, req, &len, wire, len);
	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_EQ(test, op->extent.sparse_ext_cnt, 0);
	test_put(test, req);
}

/* A read and an op with a reply, as the sub-reads of split reads have. */
static struct ceph_osd_request *test_multi_read(struct kunit *test,
						struct ceph_osd_client *osdc,
						int opcode, u64 len)
{
	struct ceph_osd_request *req;
	struct page **pages;

	req = ceph_osdc_alloc_request(osdc, NULL, 2, false, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	ceph_oid_printf(&req->r_base_oid, "obj");
	req->r_base_oloc.pool = TEST_POOL_REP;
	req->r_flags = CEPH_OSD_FLAG_READ;
	req->r_multi_data = true;

	osd_req_op_extent_init(req, 0, opcode, 0, len, 0, 0);
	pages = ceph_alloc_page_vector(calc_pages_for(0, len), GFP_KERNEL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	osd_req_op_extent_osd_data_pages(req, 0, pages, len, 0, false, true);
	if (opcode == CEPH_OSD_OP_SPARSE_READ)
		KUNIT_ASSERT_EQ(test,
				ceph_alloc_sparse_ext_map(&req->r_ops[0], 16),
				0);

	osd_req_op_init(req, 1, CEPH_OSD_OP_GET_INTERNAL_VERSIONS_V2, 0);
	pages = ceph_alloc_page_vector(1, GFP_KERNEL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	osd_req_op_raw_data_in_pages(req, 1, pages, PAGE_SIZE, 0, false, true);
	KUNIT_ASSERT_EQ(test, ceph_osdc_alloc_messages(req, GFP_KERNEL), 0);

	ceph_osdc_start_request(osdc, req);
	return req;
}

/* @n bytes of the versions op's reply after @len bytes of @wire */
static void test_check_tail(struct kunit *test, struct ceph_osd_request *req,
			    const u8 *wire, int len, int n)
{
	u8 *buf = kunit_kmalloc(test, n, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	ceph_copy_from_page_vector(test_pages(req, 1), buf, 0, n);
	KUNIT_EXPECT_MEMEQ(test, buf, wire + len, n);
	kunit_kfree(test, buf);
}

/* A short read and the next op's data, each into its own buffer */
static void multi_data_receive_test(struct kunit *test)
{
	static const u32 reads[] = { 5000, 0, 2 * TEST_CHUNK };
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	u8 *wire = kunit_kzalloc(test, 4 * TEST_CHUNK, GFP_KERNEL);
	int i, j;

	KUNIT_ASSERT_NOT_NULL(test, wire);
	for (i = 0; i < ARRAY_SIZE(reads); i++) {
		struct ceph_osd_request *req;
		u32 lens[2] = { reads[i], 30 };

		for (j = 0; j < reads[i]; j++)
			wire[j] = test_byte(j);
		for (j = 0; j < 30; j++)
			wire[reads[i] + j] = 0xa0 + j;

		req = test_multi_read(test, osdc, CEPH_OSD_OP_READ,
				      2 * TEST_CHUNK);
		test_receive(test, req, lens, wire, lens[0] + lens[1]);
		KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
		KUNIT_EXPECT_EQ(test, req->r_ops[0].outdata_len, reads[i]);
		KUNIT_EXPECT_EQ(test, req->r_ops[1].outdata_len, 30);
		test_check_data(test, test_pages(req, 0), 0, reads[i]);
		test_check_tail(test, req, wire, reads[i], 30);
		test_put(test, req);
	}
}

/* Versions for sub-read @i that agree with every other sub-read's. */
static void test_sub_versions(struct kunit *test, struct ec_split_sub *sub)
{
	int vers[6][3], s;

	for (s = 0; s < 6; s++) {
		vers[s][0] = s;
		vers[s][1] = 5;
		vers[s][2] = 1;
	}
	test_set_versions(test, sub, sub->shard, vers, 6, false);
}

/*
 * The data of sub-read @i's reply to a sparse read into @wire: extents
 * @ext of the object, their data back to back, then the versions.
 */
static int test_sub_sparse_wire(struct kunit *test, struct ceph_ec_split *sp,
				int i, const struct ceph_sparse_extent *ext,
				int n, u8 *wire, u32 *lens)
{
	struct ec_split_sub *sub = &sp->subs[i];
	struct ceph_osd_request *sreq = sub->req;

	test_sub_versions(test, sub);
	lens[0] = test_sparse_wire(wire, ext, n);
	lens[1] = sreq->r_ops[1].outdata_len;
	ceph_copy_from_page_vector(sreq->r_ops[1].raw_data_in.pages,
				   wire + lens[0], 0, lens[1]);
	/* the versions get there through the reply, or not at all */
	clear_highpage(sreq->r_ops[1].raw_data_in.pages[0]);
	return lens[0] + lens[1];
}

/* Sub-read @i's reply to a sparse read, received as the messenger does. */
static void test_sub_sparse_reply(struct kunit *test, struct ceph_ec_split *sp,
				  int i, const struct ceph_sparse_extent *ext,
				  int n)
{
	u8 *wire = kunit_kzalloc(test, 4 * TEST_CHUNK, GFP_KERNEL);
	u32 lens[2];
	int len;

	KUNIT_ASSERT_NOT_NULL(test, wire);
	len = test_sub_sparse_wire(test, sp, i, ext, n, wire, lens);
	test_receive(test, sp->subs[i].req, lens, wire, len);
	kunit_kfree(test, wire);
}

/*
 * Sub-read @i's reply to a sparse read with the map @ext as it is, which
 * the reply parser would not let through.  NULL: a reply of versions only,
 * the map as it was made.
 */
static void test_sub_sparse_done(struct kunit *test, struct ceph_ec_split *sp,
				 int i, const struct ceph_sparse_extent *ext,
				 int n)
{
	struct ec_split_sub *sub = &sp->subs[i];
	struct ceph_osd_req_op *sop = &sub->req->r_ops[0];
	int rvals[2] = {};
	u32 lens[2] = {};

	if (ext) {
		KUNIT_ASSERT_LE(test, n, sop->extent.sparse_ext_cnt);
		memcpy(sop->extent.sparse_ext, ext, n * sizeof(*ext));
		sop->extent.sparse_ext_cnt = n;
		lens[0] = 2 * sizeof(u32) + n * sizeof(*ext);
	}
	test_sub_versions(test, sub);
	lens[1] = sub->req->r_ops[1].outdata_len;
	test_reply(test, sub->req, 0, rvals, lens, NULL);
}

/* A sparse read over chunks 0-3 of "obj", as test_split_read()'s read. */
static struct ceph_osd_request *test_split_sparse_read(struct kunit *test,
						struct ceph_osd_client *osdc)
{
	struct ceph_osd_request *req;
	int i;

	req = test_read(test, osdc, TEST_POOL_EC, "obj",
			CEPH_OSD_OP_SPARSE_READ, 100, 3 * TEST_CHUNK,
			CEPH_OSD_FLAG_BALANCE_READS);
	KUNIT_ASSERT_EQ(test, ceph_alloc_sparse_ext_map(&req->r_ops[0], 16),
			0);
	/* a hole has to be zeroed, not found zero */
	for (i = 0; i < calc_pages_for(0, 3 * TEST_CHUNK); i++)
		memset_page(test_pages(req, 0)[i], 0, 0xa5, PAGE_SIZE);
	ceph_osdc_start_request(osdc, req);
	return req;
}

/* @req has completed with the extents @ext, their data in place. */
static void test_check_split_sparse(struct kunit *test,
				    struct ceph_osd_request *req,
				    const struct ceph_sparse_extent *ext, int n)
{
	struct ceph_osd_req_op *op = &req->r_ops[0];
	u32 len = 2 * sizeof(u32) + n * sizeof(*ext);
	int i;

	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_ASSERT_EQ(test, op->extent.sparse_ext_cnt, n);
	for (i = 0; i < n; i++) {
		KUNIT_EXPECT_EQ(test, op->extent.sparse_ext[i].off, ext[i].off);
		KUNIT_EXPECT_EQ(test, op->extent.sparse_ext[i].len, ext[i].len);
		len += ext[i].len;
	}
	KUNIT_EXPECT_EQ(test, req->r_result, len);
	KUNIT_EXPECT_EQ(test, op->outdata_len, len);
	if (n)
		test_check_sparse(test, test_pages(req, 0), 100, ext, n);
}

/*
 * A sparse read tells its reader where the object has data.  One of several
 * chunks is split into sparse sub-reads: each shard says where it has data
 * in its chunks, in the object's offsets, and sends just that.  The read
 * completes with the shards' extents merged, those that touch as one, and
 * the data in place with zeros between two extents.
 */
static void split_read_sparse_test(struct kunit *test)
{
	/* chunks 0 and 2 are shard 0's, 1 and 3 shard 1's */
	static const struct ceph_sparse_extent full0[] = {
		{ 100, TEST_CHUNK - 100 }, { 2 * TEST_CHUNK, TEST_CHUNK },
	};
	static const struct ceph_sparse_extent full1[] = {
		{ TEST_CHUNK, TEST_CHUNK }, { 3 * TEST_CHUNK, 100 },
	};
	static const struct ceph_sparse_extent all[] = {
		{ 100, 3 * TEST_CHUNK },
	};
	/* a hole in chunk 0, another over the start of chunk 2, no chunk 3 */
	static const struct ceph_sparse_extent holes0[] = {
		{ 100, 900 }, { 2 * TEST_CHUNK + 1000, TEST_CHUNK - 1000 },
	};
	static const struct ceph_sparse_extent holes1[] = {
		{ TEST_CHUNK, TEST_CHUNK },
	};
	static const struct ceph_sparse_extent holes[] = {
		{ 100, 900 }, { TEST_CHUNK, TEST_CHUNK },
		{ 2 * TEST_CHUNK + 1000, TEST_CHUNK - 1000 },
	};
	/* nothing in chunk 0: the read starts in a hole */
	static const struct ceph_sparse_extent lead0[] = {
		{ 2 * TEST_CHUNK, TEST_CHUNK },
	};
	static const struct ceph_sparse_extent lead[] = {
		{ TEST_CHUNK, 2 * TEST_CHUNK },
	};
	/* the object ends in chunk 1 */
	static const struct ceph_sparse_extent short0[] = {
		{ 100, TEST_CHUNK - 100 },
	};
	static const struct ceph_sparse_extent short1[] = {
		{ TEST_CHUNK, 500 },
	};
	static const struct ceph_sparse_extent shorter[] = {
		{ 100, TEST_CHUNK + 400 },
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	void *vers;
	int i;

	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	KUNIT_ASSERT_EQ(test, sp->num_subs, 2);
	for (i = 0; i < 2; i++) {
		struct ceph_osd_req_op *sop = &sp->subs[i].req->r_ops[0];

		KUNIT_EXPECT_EQ(test, sop->op, CEPH_OSD_OP_SPARSE_READ);
		KUNIT_EXPECT_EQ(test, sop->extent.offset, 100);
		KUNIT_EXPECT_EQ(test, sop->extent.length, 3 * TEST_CHUNK);
		KUNIT_EXPECT_TRUE(test, sop->extent.sparse_packed);
		/* what no reply fills in stays zero: no extents, no versions */
		KUNIT_EXPECT_NULL(test,
				  memchr_inv(sop->extent.sparse_ext, 0,
					     sop->extent.sparse_ext_cnt *
					     sizeof(*sop->extent.sparse_ext)));
		vers = kmap_local_page(sp->subs[i].req->r_ops[1].raw_data_in.pages[0]);
		KUNIT_EXPECT_NULL(test, memchr_inv(vers, 0, PAGE_SIZE));
		kunmap_local(vers);
	}
	test_sub_sparse_reply(test, sp, 0, full0, ARRAY_SIZE(full0));
	KUNIT_EXPECT_FALSE(test, completion_done(&req->r_completion));
	test_sub_sparse_reply(test, sp, 1, full1, ARRAY_SIZE(full1));
	test_check_split_sparse(test, req, all, ARRAY_SIZE(all));
	test_check_data(test, test_pages(req, 0), 100, 3 * TEST_CHUNK);
	test_put(test, req);

	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_sparse_reply(test, sp, 1, holes1, ARRAY_SIZE(holes1));
	test_sub_sparse_reply(test, sp, 0, holes0, ARRAY_SIZE(holes0));
	test_check_split_sparse(test, req, holes, ARRAY_SIZE(holes));
	KUNIT_EXPECT_EQ(test, ceph_sparse_ext_map_end(&req->r_ops[0]),
			3 * TEST_CHUNK - 100);
	test_put(test, req);

	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_sparse_reply(test, sp, 0, lead0, ARRAY_SIZE(lead0));
	test_sub_sparse_reply(test, sp, 1, holes1, ARRAY_SIZE(holes1));
	test_check_split_sparse(test, req, lead, ARRAY_SIZE(lead));
	test_put(test, req);

	/* shard 1 has nothing: chunks 1 and 3 are holes */
	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_sparse_reply(test, sp, 0, full0, ARRAY_SIZE(full0));
	test_sub_sparse_reply(test, sp, 1, NULL, 0);
	test_check_split_sparse(test, req, full0, ARRAY_SIZE(full0));
	test_put(test, req);

	/* no shard has anything */
	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_sparse_reply(test, sp, 0, NULL, 0);
	test_sub_sparse_reply(test, sp, 1, NULL, 0);
	test_check_split_sparse(test, req, NULL, 0);
	KUNIT_EXPECT_EQ(test, ceph_sparse_ext_map_end(&req->r_ops[0]), 0);
	test_put(test, req);

	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_sparse_reply(test, sp, 0, short0, ARRAY_SIZE(short0));
	test_sub_sparse_reply(test, sp, 1, short1, ARRAY_SIZE(short1));
	test_check_split_sparse(test, req, shorter, ARRAY_SIZE(shorter));
	KUNIT_EXPECT_EQ(test, ceph_sparse_ext_map_end(&req->r_ops[0]),
			TEST_CHUNK + 400);
	test_put(test, req);

	/* a plain read of the same range is split as before */
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			100, 3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_NOT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, req->r_ec_split->subs[0].req->r_ops[0].op,
			CEPH_OSD_OP_READ);
	test_put(test, req);
}

/*
 * More extents than the reader of a sparse read made room for, and more
 * than a sub-read starts with room for: both maps grow.
 */
static void split_read_sparse_many_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_sparse_extent *ext, *want;
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	int i, j;

	ext = kunit_kcalloc(test, 20, sizeof(*ext), GFP_KERNEL);
	want = kunit_kcalloc(test, 40, sizeof(*want), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	KUNIT_ASSERT_NOT_NULL(test, want);

	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	for (i = 0; i < 2; i++) {
		for (j = 0; j < 20; j++) {
			ext[j].off = i * TEST_CHUNK + 128 + 64 * j;
			ext[j].len = 16;
			want[i * 20 + j] = ext[j];
		}
		test_sub_sparse_reply(test, sp, i, ext, 20);
	}
	test_check_split_sparse(test, req, want, 40);
	test_put(test, req);

	/* 32 chunks a shard: room for an extent each from the start */
	req = test_read(test, osdc, TEST_POOL_EC, "obj",
			CEPH_OSD_OP_SPARSE_READ, 0, 64 * TEST_CHUNK,
			CEPH_OSD_FLAG_BALANCE_READS);
	KUNIT_ASSERT_EQ(test, ceph_alloc_sparse_ext_map(&req->r_ops[0], 16),
			0);
	ceph_osdc_start_request(osdc, req);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	for (i = 0; i < sp->num_subs; i++)
		KUNIT_EXPECT_EQ(test,
				sp->subs[i].req->r_ops[0].extent.sparse_ext_cnt,
				34);
	test_put(test, req);
}

/*
 * The data of a split sparse read is put in place by the shards' maps, so
 * a map that can't be right for its shard sends the read to the primary:
 * an extent that overlaps another shard's, that is in another shard's
 * chunk, that runs on into the next chunk or that has no length, and a map
 * that no reply filled in.  The reader's own map is left as it was.
 */
static void split_read_sparse_bad_map_test(struct kunit *test)
{
	static const struct ceph_sparse_extent own0[] = {
		{ 100, TEST_CHUNK - 100 },
	};
	static const struct ceph_sparse_extent own1[] = {
		{ TEST_CHUNK, TEST_CHUNK },
	};
	static const struct ceph_sparse_extent overlap1[] = {
		{ TEST_CHUNK - 50, 100 },
	};
	static const struct ceph_sparse_extent other0[] = {
		{ TEST_CHUNK, 100 },		/* chunk 1 is shard 1's */
	};
	static const struct ceph_sparse_extent across0[] = {
		{ 100, TEST_CHUNK },
	};
	static const struct ceph_sparse_extent empty0[] = {
		{ 100, 0 }, { 200, 100 },
	};
	static const struct {
		const struct ceph_sparse_extent *ext[2];
		int n[2];
		bool by_hand;
	} bad[] = {
		{ { own0, overlap1 }, { 1, 1 } },
		{ { other0, NULL }, { 1, 0 } },
		{ { across0, NULL }, { 1, 0 } },
		{ { empty0, own1 }, { 2, 1 }, true },
		{ { NULL, own1 }, { 0, 1 }, true },
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i, j;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		struct ceph_osd_request *req = test_split_sparse_read(test,
								      osdc);
		struct ceph_ec_split *sp = req->r_ec_split;

		KUNIT_ASSERT_NOT_NULL(test, sp);
		for (j = 0; j < 2; j++) {
			if (bad[i].by_hand && (bad[i].ext[j] != own1))
				test_sub_sparse_done(test, sp, j,
						     bad[i].ext[j],
						     bad[i].n[j]);
			else
				test_sub_sparse_reply(test, sp, j,
						      bad[i].ext[j],
						      bad[i].n[j]);
		}
		KUNIT_EXPECT_FALSE_MSG(test,
				       completion_done(&req->r_completion),
				       "map %d", i);
		KUNIT_EXPECT_NULL(test, req->r_ec_split);
		KUNIT_EXPECT_EQ_MSG(test, test_osd(req), acting.primary,
				    "map %d", i);
		KUNIT_EXPECT_EQ(test, req->r_ops[0].extent.sparse_ext_cnt, 16);
		test_put(test, req);
	}
}

/*
 * A shard that sends more data than its part of the range: the reply is
 * refused before any of it is read, as one that is malformed.
 */
static void split_read_sparse_oversize_test(struct kunit *test)
{
	/* 100 bytes of chunk 3, which is shard 1's, on top of its own */
	static const struct ceph_sparse_extent ext[] = {
		{ 100, TEST_CHUNK - 100 }, { 2 * TEST_CHUNK, TEST_CHUNK },
		{ 3 * TEST_CHUNK, 100 },
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	u8 *wire = kunit_kzalloc(test, 4 * TEST_CHUNK, GFP_KERNEL);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	struct ceph_msg *msg;
	u32 lens[2];
	int len, pos;

	KUNIT_ASSERT_NOT_NULL(test, wire);
	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	len = test_sub_sparse_wire(test, sp, 0, ext, ARRAY_SIZE(ext), wire,
				   lens);
	KUNIT_EXPECT_EQ(test, test_receive_data(test, sp->subs[0].req, lens,
						wire, len, &msg, &pos),
			-EREMOTEIO);
	ceph_msg_put(msg);
	KUNIT_EXPECT_FALSE(test, completion_done(&req->r_completion));
	test_put(test, req);
}

/*
 * The reply parser takes an extent of no length for the end of the reply.
 * The reply is then handled with the rest of it unread: the shard looks
 * like a hole, and its versions are whatever an earlier reply left there.
 * The map does not account for what the shard said it sent, so the read
 * goes to the primary.
 */
static void split_read_sparse_early_end_test(struct kunit *test)
{
	static const struct ceph_sparse_extent ext0[] = {
		{ 100, 0 }, { 200, 100 },
	};
	static const struct ceph_sparse_extent ext1[] = {
		{ TEST_CHUNK, TEST_CHUNK },
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	u8 *wire = kunit_kzalloc(test, 4 * TEST_CHUNK, GFP_KERNEL);
	struct ceph_osd_request *req, *sreq;
	struct ceph_ec_split *sp;
	struct ceph_osds acting;
	struct ceph_msg *msg;
	struct ceph_pg pgid;
	struct ceph_osd *osd;
	u32 lens[2];
	int len, pos;

	KUNIT_ASSERT_NOT_NULL(test, wire);
	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	sreq = sp->subs[0].req;
	osd = sreq->r_osd;

	len = test_sub_sparse_wire(test, sp, 0, ext0, ARRAY_SIZE(ext0), wire,
				   lens);
	KUNIT_EXPECT_EQ(test, test_receive_data(test, sreq, lens, wire, len,
						&msg, &pos), 0);
	KUNIT_EXPECT_LT(test, pos, len);
	KUNIT_EXPECT_EQ(test, sreq->r_ops[0].extent.sparse_ext_cnt, 0);
	/* versions that an earlier reply to the sub-read left behind */
	test_sub_versions(test, &sp->subs[0]);
	handle_reply(osd, msg);
	ceph_msg_put(msg);

	test_sub_sparse_reply(test, sp, 1, ext1, ARRAY_SIZE(ext1));
	KUNIT_EXPECT_FALSE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	test_put(test, req);
}

/* A split sparse read cancelled with one shard's map in: nothing is left. */
static void split_read_sparse_cancel_test(struct kunit *test)
{
	static const struct ceph_sparse_extent ext0[] = {
		{ 100, TEST_CHUNK - 100 }, { 2 * TEST_CHUNK, TEST_CHUNK },
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;

	req = test_split_sparse_read(test, osdc);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_sparse_reply(test, sp, 0, ext0, ARRAY_SIZE(ext0));
	ceph_osdc_cancel_request(req);
	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, atomic_read(&osdc->num_requests), 0);
	KUNIT_EXPECT_EQ(test, req->r_ops[0].extent.sparse_ext_cnt, 16);
	ceph_osdc_put_request(req);
}

/*
 * The chunks of a split read are copied into the reader's buffer: a read
 * whose buffer is shorter than the read is not split, and a sparse one fails.
 */
static void split_read_short_buffer_test(struct kunit *test)
{
	static const int opcodes[] = {
		CEPH_OSD_OP_READ, CEPH_OSD_OP_SPARSE_READ,
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	for (i = 0; i < ARRAY_SIZE(opcodes); i++) {
		struct ceph_osd_request *req;

		req = test_read(test, osdc, TEST_POOL_EC, "obj", opcodes[i],
				100, 3 * TEST_CHUNK,
				CEPH_OSD_FLAG_BALANCE_READS);
		if (opcodes[i] == CEPH_OSD_OP_SPARSE_READ)
			KUNIT_ASSERT_EQ(test,
					ceph_alloc_sparse_ext_map(&req->r_ops[0],
								  16), 0);
		req->r_ops[0].extent.osd_data.length -= 1;
		ceph_osdc_start_request(osdc, req);
		KUNIT_EXPECT_NULL(test, req->r_ec_split);
		if (opcodes[i] == CEPH_OSD_OP_SPARSE_READ)
			KUNIT_EXPECT_EQ(test, req->r_result, -EIO);
		else
			KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
		req->r_ops[0].extent.osd_data.length += 1;
		test_put(test, req);
	}
}

/* client_map with TEST_POOL_EC as a 4+2 pool */
static struct test_osdmap *test_map_4_2(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);

	tm->pools[1].size = 6;
	tm->pools[1].stripe_width = 4 * TEST_CHUNK;
	tm->pools[1].ec_data_shard_count = 4;
	tm->pools[1].nonprimary_shards[0] = BIT(1) | BIT(2) | BIT(3);
	return tm;
}

/*
 * Sub-read @i's reply as data shard @raw of a pool of @k data shards
 * gives it, whatever the split took the sub-read for: up to @max_len bytes
 * of @raw's chunks of the read, and the same version for every shard.
 */
static void test_raw_reply(struct kunit *test, struct ceph_ec_split *sp,
			   int i, u32 raw, u32 k, u32 max_len)
{
	struct ec_split_sub *sub = &sp->subs[i];
	struct ceph_osd_request *sreq = sub->req;
	struct ceph_osd_req_op *op = &sp->req->r_ops[0];
	struct page **pages = sreq->r_ops[0].extent.osd_data.pages;
	u64 off = op->extent.offset, end = off + op->extent.length, c, r;
	int rvals[2] = {}, vers[6][3], s;
	u32 lens[2] = {}, n = 0;

	for (c = div_u64(off, TEST_CHUNK); c * TEST_CHUNK < end; c++) {
		u64 from = max(off, c * TEST_CHUNK);
		u64 to = min(end, (c + 1) * TEST_CHUNK);
		u32 len;

		r = c;
		if (do_div(r, k) != raw)
			continue;
		len = min_t(u64, to - from, max_len - n);
		test_fill(test, pages, n, from, len);
		n += len;
	}
	for (s = 0; s < 6; s++) {
		vers[s][0] = s;
		vers[s][1] = 5;
		vers[s][2] = 1;
	}
	lens[0] = n;
	test_set_versions(test, sub, sub->shard, vers, 6, false);
	lens[1] = sreq->r_ops[1].outdata_len;
	test_reply(test, sreq, 0, rvals, lens, NULL);
}

/*
 * Reads of a 4+2 pool that start on another data shard than shard 0, two
 * of them over fewer shards than the pool has: each sub-read goes to the
 * shard of its chunks, and the data is put together in order.
 */
static void split_read_shard_order_test(struct kunit *test)
{
	static const struct {
		u64 off, len;
		int n;
		int shards[4];
		u32 lens[4];
	} cases[] = {
		/* chunks 1-3 */
		{ TEST_CHUNK + 100, 2 * TEST_CHUNK, 3, { 1, 2, 3 },
		  { TEST_CHUNK - 100, TEST_CHUNK, 100 } },
		/* chunk 3, then 4 and 5 on shards 0 and 1 of the next stripe */
		{ 3 * TEST_CHUNK + 100, 2 * TEST_CHUNK, 3, { 3, 0, 1 },
		  { TEST_CHUNK - 100, TEST_CHUNK, 100 } },
		/* chunks 2-6: shard 2 has 2 and 6 */
		{ 2 * TEST_CHUNK, 5 * TEST_CHUNK, 4, { 2, 3, 0, 1 },
		  { 2 * TEST_CHUNK, TEST_CHUNK, TEST_CHUNK, TEST_CHUNK } },
	};
	struct ceph_osd_client *osdc = test_osdc(test, test_map_4_2(test));
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i, j;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	KUNIT_ASSERT_EQ(test, acting.size, 6);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct ceph_osd_request *req;
		struct ceph_ec_split *sp;

		req = test_read(test, osdc, TEST_POOL_EC, "obj",
				CEPH_OSD_OP_READ, cases[i].off, cases[i].len,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		sp = req->r_ec_split;
		KUNIT_ASSERT_NOT_NULL(test, sp);
		KUNIT_ASSERT_EQ(test, sp->num_subs, cases[i].n);
		for (j = 0; j < cases[i].n; j++) {
			struct ceph_osd_request *sreq = sp->subs[j].req;
			int shard = cases[i].shards[j];

			KUNIT_EXPECT_EQ_MSG(test, sreq->r_t.spgid.shard, shard,
					    "case %d sub %d", i, j);
			KUNIT_EXPECT_EQ_MSG(test, test_osd(sreq),
					    acting.osds[shard],
					    "case %d sub %d", i, j);
			KUNIT_EXPECT_EQ_MSG(test, sp->subs[j].len,
					    cases[i].lens[j],
					    "case %d sub %d", i, j);
		}
		/* the replies in the other order */
		for (j = cases[i].n - 1; j >= 0; j--)
			test_raw_reply(test, sp, j, cases[i].shards[j], 4,
				       U32_MAX);
		KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
		KUNIT_EXPECT_EQ(test, req->r_result, cases[i].len);
		test_check_data(test, test_pages(req, 0), cases[i].off,
				cases[i].len);
		test_put(test, req);
	}
}

/*
 * Split reads of an object that ends within the read: the result is what
 * the primary gives, the bytes up to the end of the object.
 */
static void split_read_short_object_test(struct kunit *test)
{
	static const u32 cases[][3] = {
		/* shard 0's bytes, shard 1's, the result */
		{ TEST_CHUNK - 100, 1000, TEST_CHUNK + 900 },	/* in chunk 1 */
		{ TEST_CHUNK - 100, TEST_CHUNK, 2 * TEST_CHUNK - 100 },
		{ TEST_CHUNK + 400, TEST_CHUNK, 2 * TEST_CHUNK + 400 },
		{ TEST_CHUNK - 100, 0, TEST_CHUNK - 100 },	/* at chunk 1 */
		{ 0, 0, 0 },					/* before it */
	};
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct ceph_osd_request *req;
		struct ceph_ec_split *sp;

		req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
		sp = req->r_ec_split;
		KUNIT_ASSERT_NOT_NULL(test, sp);
		test_raw_reply(test, sp, 0, 0, 2, cases[i][0]);
		test_raw_reply(test, sp, 1, 1, 2, cases[i][1]);
		KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
		KUNIT_EXPECT_EQ_MSG(test, req->r_result, cases[i][2],
				    "case %d", i);
		KUNIT_EXPECT_EQ_MSG(test, req->r_ops[0].outdata_len,
				    cases[i][2], "case %d", i);
		if (cases[i][2])
			test_check_data(test, test_pages(req, 0), 100,
					cases[i][2]);
		test_put(test, req);
	}
}

/*
 * GET_INTERNAL_VERSIONS_V2 failing with -EOPNOTSUPP: the read goes to the
 * primary, later reads of several chunks are not split, and reads of one
 * chunk still go to their shard.
 */
static void split_read_v2_latch_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_sub_error(test, sp, 0, -EOPNOTSUPP);
	test_sub_reply(test, sp, 1, -1, U32_MAX);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(osdc->ec_split_v2_unsupported));
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	if (test_osd(req) == acting.primary) {
		test_read_reply(test, req);
		KUNIT_EXPECT_EQ(test, req->r_result, 3 * TEST_CHUNK);
		test_check_data(test, test_pages(req, 0), 100,
				3 * TEST_CHUNK);
	}
	test_put(test, req);

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			100, 3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	test_put(test, req);

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			TEST_CHUNK + 100, 1000, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.osds[1]);
	KUNIT_EXPECT_TRUE(test, req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
	test_put(test, req);
}

/* The sub-reads of a CephFS read carry its truncation. */
static void split_read_truncate_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	int i;

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			100, 3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	req->r_ops[0].extent.truncate_seq = 7;
	req->r_ops[0].extent.truncate_size = 2 * TEST_CHUNK;
	ceph_osdc_start_request(osdc, req);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	for (i = 0; i < sp->num_subs; i++) {
		struct ceph_osd_req_op *sop = &sp->subs[i].req->r_ops[0];

		KUNIT_EXPECT_EQ(test, sop->extent.offset, 100);
		KUNIT_EXPECT_EQ(test, sop->extent.length, 3 * TEST_CHUNK);
		KUNIT_EXPECT_EQ(test, sop->extent.truncate_seq, 7);
		KUNIT_EXPECT_EQ(test, sop->extent.truncate_size,
				2 * TEST_CHUNK);
	}
	test_put(test, req);
}

/* Work that holds an ordered queue until @go */
struct test_hold {
	struct work_struct work;
	struct completion go;
};

static void test_hold_fn(struct work_struct *work)
{
	wait_for_completion(&container_of(work, struct test_hold, work)->go);
}

/*
 * A split read in flight when the client's requests are aborted, as a
 * blocklisted CephFS client does to recover its session: it fails with the
 * abort's error like every other request in flight, also when its aborted
 * sub-reads come back after the abort is over.
 */
static void split_read_abort_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct test_hold hold;

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	KUNIT_ASSERT_NOT_NULL(test, req->r_ec_split);

	/* the aborted sub-reads' callbacks wait behind this */
	INIT_WORK_ONSTACK(&hold.work, test_hold_fn);
	init_completion(&hold.go);
	queue_work(osdc->completion_wq, &hold.work);
	ceph_osdc_abort_requests(osdc, -EIO);
	ceph_osdc_clear_abort_err(osdc);
	complete(&hold.go);
	ceph_osdc_flush_completions(osdc);
	destroy_work_on_stack(&hold.work);

	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_EQ(test, req->r_result, -EIO);
	KUNIT_EXPECT_EQ(test, test_osd(req), -1);
	test_put(test, req);
}

/* Sub-read @i of @sp completed with @err as libceph does, its callback queued */
static void test_sub_complete(struct ceph_ec_split *sp, int i, int err)
{
	struct ceph_osd_request *sreq = sp->subs[i].req;
	struct ceph_osd_client *osdc = sreq->r_osdc;
	struct ceph_osd *osd = sreq->r_osd;

	down_write(&osdc->lock);
	mutex_lock(&osd->lock);
	complete_request(sreq, err);
	mutex_unlock(&osd->lock);
	up_write(&osdc->lock);
}

/*
 * The client's requests aborted when a split read's sub-reads have come
 * back, failed, and its finish has yet to run: the abort finds nothing of
 * the read, which then fails with the abort's error all the same, also
 * when the abort is over by the time the finish runs.
 */
static void split_read_abort_finished_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	struct test_hold hold;

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);

	INIT_WORK_ONSTACK(&hold.work, test_hold_fn);
	init_completion(&hold.go);
	queue_work(osdc->completion_wq, &hold.work);
	test_sub_complete(sp, 0, -EAGAIN);
	test_sub_complete(sp, 1, -EAGAIN);
	ceph_osdc_abort_requests(osdc, -EIO);
	ceph_osdc_clear_abort_err(osdc);
	complete(&hold.go);
	ceph_osdc_flush_completions(osdc);
	destroy_work_on_stack(&hold.work);

	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_EQ(test, req->r_result, -EIO);
	KUNIT_EXPECT_EQ(test, test_osd(req), -1);
	test_put(test, req);
}

/*
 * A split read whose sub-reads time out (osd_request_timeout): it fails
 * with -ETIMEDOUT, as it would sent whole, rather than go to the primary.
 */
static void split_read_timeout_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;
	int i;

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);

	osdc->client->options->osd_request_timeout = HZ;
	for (i = 0; i < sp->num_subs; i++)
		sp->subs[i].req->r_start_stamp = jiffies - 2 * HZ;
	handle_timeout(&osdc->timeout_work.work);
	ceph_osdc_flush_completions(osdc);

	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_EQ(test, req->r_result, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, test_osd(req), -1);
	test_put(test, req);
}

/* Whether a task waits for @m */
static bool test_mutex_waited(struct mutex *m)
{
	bool ret;

	raw_spin_lock(&m->wait_lock);
	ret = m->first_waiter;
	raw_spin_unlock(&m->wait_lock);
	return ret;
}

struct test_complete_work {
	struct work_struct work;
	struct ceph_osd_request *req;
};

/* @req failed by libceph, as a map change fails a sub-read */
static void test_complete_fn(struct work_struct *work)
{
	struct test_complete_work *tw = container_of(work,
						     struct test_complete_work,
						     work);
	struct ceph_osd_client *osdc = tw->req->r_osdc;
	struct ceph_osd *osd = tw->req->r_osd;

	down_write(&osdc->lock);
	mutex_lock(&osd->lock);
	complete_request(tw->req, -EAGAIN);
	mutex_unlock(&osd->lock);
	up_write(&osdc->lock);
}

/*
 * A sub-read failed while its reply is being received: the reply is
 * revoked while the sub-read is still linked, as the connection's worker,
 * holding the connection's mutex, looks it up as it goes through a sparse
 * reply and faults the connection if it is gone.
 */
static void split_read_revoke_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req, *sreq, *found;
	struct test_complete_work tw;
	struct ceph_connection *con;
	struct ceph_osd *osd;
	int state, i;

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	KUNIT_ASSERT_NOT_NULL(test, req->r_ec_split);
	sreq = req->r_ec_split->subs[0].req;
	osd = sreq->r_osd;
	KUNIT_ASSERT_NOT_NULL(test, osd);
	con = &osd->o_con;

	/* the worker is receiving its reply */
	cancel_delayed_work_sync(&con->work);
	mutex_lock(&con->mutex);
	state = con->state;
	con->state = CEPH_CON_S_OPEN;
	con->in_msg = ceph_msg_get(sreq->r_reply);
	sreq->r_reply->con = con;

	INIT_WORK_ONSTACK(&tw.work, test_complete_fn);
	tw.req = sreq;
	queue_work(system_unbound_wq, &tw.work);
	/* until it waits for the connection's mutex */
	for (i = 0; i < 1000 && !test_mutex_waited(&con->mutex); i++)
		msleep(2);
	KUNIT_EXPECT_TRUE(test, test_mutex_waited(&con->mutex));
	spin_lock(&osd->o_requests_lock);
	found = lookup_request(&osd->o_requests, sreq->r_tid);
	spin_unlock(&osd->o_requests_lock);
	mutex_unlock(&con->mutex);
	flush_work(&tw.work);
	destroy_work_on_stack(&tw.work);

	KUNIT_EXPECT_PTR_EQ(test, found, sreq);
	KUNIT_EXPECT_NULL(test, con->in_msg);
	sreq->r_reply->con = NULL;
	con->state = state;
	test_put(test, req);
}

/*
 * A read from replicas of a replicated pool, which is never split, is not
 * mapped to its OSDs to find that out: it is mapped once, when it is sent,
 * as before EC direct reads.
 */
static void split_plan_rep_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ec_split_plan plan;

	req = test_read(test, osdc, TEST_POOL_REP, "obj", CEPH_OSD_OP_READ,
			100, 3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	down_read(&osdc->lock);
	KUNIT_EXPECT_FALSE(test, plan_ec_split_read(req, &plan));
	up_read(&osdc->lock);
	KUNIT_EXPECT_EQ(test, req->r_t.epoch, 0);
	ceph_osdc_put_request(req);
}

/*
 * A request sent again elsewhere after a map change, while its reply is
 * being received on its old OSD's connection: the reply is revoked as the
 * request leaves that OSD, as the worker would look the request up there
 * at the next op of a sparse reply and fault the connection.
 */
static void resend_revoke_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_connection *con;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int state;

	test_acting(osdc, TEST_POOL_REP, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_REP, "obj", CEPH_OSD_OP_READ, 0,
			1000, 0);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_EQ(test, test_osd(req), acting.primary);
	con = &req->r_osd->o_con;

	cancel_delayed_work_sync(&con->work);
	mutex_lock(&con->mutex);
	state = con->state;
	con->state = CEPH_CON_S_OPEN;
	con->in_msg = ceph_msg_get(req->r_reply);
	req->r_reply->con = con;
	mutex_unlock(&con->mutex);

	tm->out = BIT(acting.primary);
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_NE(test, test_osd(req), acting.primary);
	KUNIT_EXPECT_NULL(test, con->in_msg);

	mutex_lock(&con->mutex);
	if (con->in_msg) {
		ceph_msg_put(con->in_msg);
		con->in_msg = NULL;
	}
	con->state = state;
	mutex_unlock(&con->mutex);
	req->r_reply->con = NULL;
	test_put(test, req);
}

static struct ceph_osd_request *handover_req;

/* get_reply(), then the reader is killed before the worker has the mutex */
static struct ceph_msg *test_alloc_then_cancel(struct ceph_connection *con,
					       struct ceph_msg_header *hdr,
					       int *skip)
{
	struct ceph_msg *m = get_reply(con, hdr, skip);

	ceph_osdc_cancel_request(handover_req);
	return m;
}

/*
 * A request cancelled after get_reply() has handed its reply to the
 * connection, which drops its mutex for that, but before the connection has
 * taken the reply up: the connection must not receive into the buffers of
 * the finished request.
 */
static void handover_revoke_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	const struct ceph_connection_operations *ops;
	struct ceph_connection_operations cancel_ops;
	struct ceph_msg_header hdr = {};
	struct ceph_osd_request *req;
	struct ceph_connection *con;
	int state, skip = 0, ret;

	req = test_read(test, osdc, TEST_POOL_REP, "obj", CEPH_OSD_OP_READ, 0,
			1000, 0);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_GE(test, test_osd(req), 0);
	con = &req->r_osd->o_con;

	hdr.type = cpu_to_le16(CEPH_MSG_OSD_OPREPLY);
	hdr.tid = cpu_to_le64(req->r_tid);
	hdr.front_len = cpu_to_le32(100);
	hdr.data_len = cpu_to_le32(1000);
	hdr.src.num = cpu_to_le64(test_osd(req));

	cancel_delayed_work_sync(&con->work);
	mutex_lock(&con->mutex);
	state = con->state;
	con->state = CEPH_CON_S_OPEN;
	ops = con->ops;
	cancel_ops = *ops;
	cancel_ops.alloc_msg = test_alloc_then_cancel;
	con->ops = &cancel_ops;
	handover_req = req;
	ret = ceph_con_in_msg_alloc(con, &hdr, &skip);
	con->ops = ops;

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, test_osd(req), -1);
	KUNIT_EXPECT_NULL(test, con->in_msg);
	KUNIT_EXPECT_EQ(test, skip, 1);

	if (con->in_msg) {
		ceph_msg_put(con->in_msg);
		con->in_msg = NULL;
	}
	con->state = state;
	mutex_unlock(&con->mutex);
	test_put(test, req);
}

/*
 * A request has one reply message, and it goes with the request from one
 * OSD session to the next: two connections' workers can each be handed the
 * same message.  What the tests of that share with their alloc_msg hooks.
 */
static struct {
	struct kunit *test;
	struct ceph_osd_request *req;
	const struct test_osdmap *map;		/* moves req off osdA */
	bool complete;				/* osdB's reply completes req */
	struct ceph_msg *msg_a, *msg_b;		/* what get_reply() gave each */
	struct ceph_connection *con_b;
	struct ceph_msg *in_msg_b;		/* what osdB's worker took up */
	int state_b, ret_b, skip_b;

	/* osdA's worker as a thread, for two windows that overlap */
	struct ceph_connection *con_a;
	struct ceph_msg_header hdr_a;
	struct completion in_window, resume, done;
	int ret_a, skip_a;
} ho;

/* The data of the reply that a connection has taken up arrives. */
static void test_receive_into(struct ceph_msg *msg, u32 len)
{
	struct ceph_msg_data_cursor cursor;

	ceph_msg_data_cursor_init(&cursor, msg, len);
	while (cursor.total_resid) {
		size_t off, n;
		struct page *page = ceph_msg_data_next(&cursor, &off, &n);

		memset_page(page, off, 0xee, n);
		ceph_msg_data_advance(&cursor, n);
	}
}

/*
 * osdA's worker is between get_reply() and its connection's mutex.  A map
 * moves the request to osdB, osdB answers, and osdB's worker is handed the
 * same reply message and takes it up.  With ho.complete that reply is then
 * all in and the read completes.
 */
static struct ceph_msg *test_alloc_then_move(struct ceph_connection *con,
					     struct ceph_msg_header *hdr,
					     int *skip)
{
	struct ceph_msg *m = get_reply(con, hdr, skip);
	struct ceph_osd_request *req = ho.req;
	struct ceph_msg_header hdr_b = *hdr;
	struct ceph_connection *con_b;

	ho.msg_a = m;
	test_apply_map(ho.test, req->r_osdc, ho.map);
	if (!req->r_osd || &req->r_osd->o_con == con)
		return m;

	con_b = &req->r_osd->o_con;
	hdr_b.src.num = cpu_to_le64(test_osd(req));
	cancel_delayed_work_sync(&con_b->work);
	mutex_lock(&con_b->mutex);
	ho.state_b = con_b->state;
	con_b->state = CEPH_CON_S_OPEN;
	ho.ret_b = ceph_con_in_msg_alloc(con_b, &hdr_b, &ho.skip_b);
	ho.in_msg_b = con_b->in_msg;
	if (ho.complete && con_b->in_msg) {
		ceph_msg_put(con_b->in_msg);
		con_b->in_msg = NULL;
	}
	ho.con_b = con_b;
	mutex_unlock(&con_b->mutex);

	if (ho.complete && ho.in_msg_b)
		test_read_reply(ho.test, req);
	return m;
}

static void handover_move(struct kunit *test, bool complete)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	const struct ceph_connection_operations *ops;
	struct ceph_connection_operations move_ops;
	struct ceph_msg_header hdr = {};
	struct ceph_osd_request *req;
	struct ceph_connection *con;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int state, skip = 0, ret;

	test_acting(osdc, TEST_POOL_REP, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_REP, "obj", CEPH_OSD_OP_READ, 0,
			1000, 0);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_EQ(test, test_osd(req), acting.primary);
	con = &req->r_osd->o_con;

	/* out, not down: osdA's session and its connection stay open */
	tm->out = BIT(acting.primary);
	memset(&ho, 0, sizeof(ho));
	ho.test = test;
	ho.req = req;
	ho.map = tm;
	ho.complete = complete;

	hdr.type = cpu_to_le16(CEPH_MSG_OSD_OPREPLY);
	hdr.tid = cpu_to_le64(req->r_tid);
	hdr.front_len = cpu_to_le32(100);
	hdr.data_len = cpu_to_le32(1000);
	hdr.src.num = cpu_to_le64(test_osd(req));

	cancel_delayed_work_sync(&con->work);
	mutex_lock(&con->mutex);
	state = con->state;
	con->state = CEPH_CON_S_OPEN;
	ops = con->ops;
	move_ops = *ops;
	move_ops.alloc_msg = test_alloc_then_move;
	con->ops = &move_ops;
	ret = ceph_con_in_msg_alloc(con, &hdr, &skip);
	con->ops = ops;

	/* both workers were handed the read's one reply message */
	KUNIT_EXPECT_PTR_EQ(test, ho.msg_a, req->r_reply);
	/* osdB's worker took the reply up ... */
	KUNIT_EXPECT_NOT_NULL(test, ho.con_b);
	KUNIT_EXPECT_EQ(test, ho.ret_b, 0);
	KUNIT_EXPECT_EQ(test, ho.skip_b, 0);
	KUNIT_EXPECT_PTR_EQ(test, ho.in_msg_b, req->r_reply);
	if (complete)
		KUNIT_EXPECT_EQ(test, test_osd(req), -1);

	/* ... so osdA's worker, late, has nothing to receive into */
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, con->in_msg);
	KUNIT_EXPECT_EQ(test, skip, 1);
	if (!complete && ho.con_b) {
		/* the message is still osdB's alone */
		KUNIT_EXPECT_PTR_EQ(test, ho.con_b->in_msg, req->r_reply);
		KUNIT_EXPECT_PTR_EQ(test, req->r_reply->con, ho.con_b);
	}

	if (con->in_msg) {
		/* osdA's copy of the reply arrives */
		test_receive_into(con->in_msg, 1000);
		ceph_msg_put(con->in_msg);
		con->in_msg = NULL;
	}
	/* the read that completed still has what osdB sent */
	if (complete)
		test_check_data(test, test_pages(req, 0), 0, 1000);

	con->state = state;
	mutex_unlock(&con->mutex);
	if (ho.con_b) {
		mutex_lock(&ho.con_b->mutex);
		if (ho.con_b->in_msg) {
			ceph_msg_put(ho.con_b->in_msg);
			ho.con_b->in_msg = NULL;
		}
		ho.con_b->state = ho.state_b;
		mutex_unlock(&ho.con_b->mutex);
	}
	test_put(test, req);
}

/*
 * A map moves a read to another OSD after get_reply() has handed its reply
 * to the first OSD's connection, and the second OSD's connection is
 * receiving its own reply into the same message when the first one's
 * worker gets its mutex back: the first must not take the message up too.
 */
static void handover_move_test(struct kunit *test)
{
	handover_move(test, false);
}

/*
 * The same, but the second OSD's reply is all in and the read has
 * completed: the first connection must not receive into its buffers.
 */
static void handover_move_complete_test(struct kunit *test)
{
	handover_move(test, true);
}

/* osdA's worker: a reply's header is in, and it stops after get_reply() */
static struct ceph_msg *test_alloc_then_wait(struct ceph_connection *con,
					     struct ceph_msg_header *hdr,
					     int *skip)
{
	struct ceph_msg *m = get_reply(con, hdr, skip);

	ho.msg_a = m;
	complete_all(&ho.in_window);
	wait_for_completion(&ho.resume);
	return m;
}

static int test_handover_worker(void *arg)
{
	struct ceph_connection *con = ho.con_a;

	mutex_lock(&con->mutex);
	ho.ret_a = ceph_con_in_msg_alloc(con, &ho.hdr_a, &ho.skip_a);
	mutex_unlock(&con->mutex);
	complete_all(&ho.done);
	return 0;
}

/*
 * osdB's worker after its own get_reply(): osdA's worker wakes up on its
 * closed connection, then the reader is killed.
 */
static struct ceph_msg *test_alloc_then_wake(struct ceph_connection *con,
					     struct ceph_msg_header *hdr,
					     int *skip)
{
	struct ceph_msg *m = get_reply(con, hdr, skip);

	ho.msg_b = m;
	complete_all(&ho.resume);
	wait_for_completion(&ho.done);
	ceph_osdc_cancel_request(ho.req);
	return m;
}

/*
 * An OSD goes down after get_reply() has handed a read's reply to its
 * connection: the session is closed and the read is sent to another OSD,
 * whose worker is handed the same message.  The first worker then finds
 * its connection closed and gives the message up.  That must leave the
 * second connection's hand-over as it was: the read is cancelled before
 * the second worker has taken the message up, and it must skip the reply.
 */
static void handover_close_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	const struct ceph_connection_operations *ops_a, *ops_b;
	struct ceph_connection_operations wait_ops, wake_ops;
	struct ceph_connection *con_a, *con_b;
	struct ceph_msg_header hdr_b;
	struct ceph_osd_request *req;
	struct task_struct *worker;
	struct ceph_osds acting;
	struct ceph_osd *osd_a;
	struct ceph_pg pgid;
	int state_b, skip_b = 0, ret_b;

	test_acting(osdc, TEST_POOL_REP, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_REP, "obj", CEPH_OSD_OP_READ, 0,
			1000, 0);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_EQ(test, test_osd(req), acting.primary);
	/* a connection's worker holds its session while it runs */
	osd_a = get_osd(req->r_osd);
	con_a = &osd_a->o_con;

	memset(&ho, 0, sizeof(ho));
	ho.test = test;
	ho.req = req;
	ho.con_a = con_a;
	init_completion(&ho.in_window);
	init_completion(&ho.resume);
	init_completion(&ho.done);
	ho.hdr_a.type = cpu_to_le16(CEPH_MSG_OSD_OPREPLY);
	ho.hdr_a.tid = cpu_to_le64(req->r_tid);
	ho.hdr_a.front_len = cpu_to_le32(100);
	ho.hdr_a.data_len = cpu_to_le32(1000);
	ho.hdr_a.src.num = cpu_to_le64(test_osd(req));

	cancel_delayed_work_sync(&con_a->work);
	mutex_lock(&con_a->mutex);
	con_a->state = CEPH_CON_S_OPEN;
	ops_a = con_a->ops;
	wait_ops = *ops_a;
	wait_ops.alloc_msg = test_alloc_then_wait;
	con_a->ops = &wait_ops;
	mutex_unlock(&con_a->mutex);

	worker = kthread_run(test_handover_worker, NULL, "ceph-test-osdA");
	KUNIT_ASSERT_FALSE(test, IS_ERR(worker));
	wait_for_completion(&ho.in_window);

	tm->down = BIT(acting.primary);
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_EQ(test, con_a->state, CEPH_CON_S_CLOSED);
	KUNIT_EXPECT_NE(test, test_osd(req), acting.primary);
	if (!req->r_osd || osd_homeless(req->r_osd)) {
		KUNIT_FAIL(test, "the read was not sent to another OSD");
		goto out;
	}

	con_b = &req->r_osd->o_con;
	hdr_b = ho.hdr_a;
	hdr_b.src.num = cpu_to_le64(test_osd(req));
	cancel_delayed_work_sync(&con_b->work);
	mutex_lock(&con_b->mutex);
	state_b = con_b->state;
	con_b->state = CEPH_CON_S_OPEN;
	ops_b = con_b->ops;
	wake_ops = *ops_b;
	wake_ops.alloc_msg = test_alloc_then_wake;
	con_b->ops = &wake_ops;
	ret_b = ceph_con_in_msg_alloc(con_b, &hdr_b, &skip_b);
	con_b->ops = ops_b;

	/* both workers were handed the read's one reply message */
	KUNIT_EXPECT_PTR_EQ(test, ho.msg_a, req->r_reply);
	KUNIT_EXPECT_PTR_EQ(test, ho.msg_b, req->r_reply);
	/* osdA's worker found its connection closed */
	KUNIT_EXPECT_EQ(test, ho.ret_a, -EAGAIN);
	KUNIT_EXPECT_NULL(test, con_a->in_msg);
	/* the read was cancelled in osdB's window: nothing to receive into */
	KUNIT_EXPECT_EQ(test, test_osd(req), -1);
	KUNIT_EXPECT_EQ(test, ret_b, 0);
	KUNIT_EXPECT_NULL(test, con_b->in_msg);
	KUNIT_EXPECT_EQ(test, skip_b, 1);

	if (con_b->in_msg) {
		ceph_msg_put(con_b->in_msg);
		con_b->in_msg = NULL;
	}
	con_b->state = state_b;
	mutex_unlock(&con_b->mutex);
out:
	complete_all(&ho.resume);
	wait_for_completion(&ho.done);
	mutex_lock(&con_a->mutex);
	con_a->ops = ops_a;
	mutex_unlock(&con_a->mutex);
	put_osd(osd_a);
	test_put(test, req);
}

/*
 * A map that moves one of the split read's shards to another OSD, but not
 * the primary, between planning the split and sending it: the sub-reads
 * go to the OSDs of the new map.
 */
static void split_read_map_change_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_osds acting, now;
	struct ec_split_plan plan;
	struct ceph_ec_split *sp;
	struct ceph_pg pgid;
	int i;

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			100, 3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);

	/* as ceph_osdc_start_request() does, with a map in between */
	down_read(&osdc->lock);
	KUNIT_ASSERT_TRUE(test, plan_ec_split_read(req, &plan));
	up_read(&osdc->lock);
	sp = prepare_ec_split_read(req, &plan);
	KUNIT_ASSERT_NOT_NULL(test, sp);

	tm->out = BIT(acting.osds[1]);
	test_apply_map(test, osdc, tm);
	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &now);
	KUNIT_ASSERT_EQ(test, now.primary, acting.primary);
	KUNIT_ASSERT_NE(test, now.osds[1], acting.osds[1]);
	KUNIT_ASSERT_NE(test, now.osds[1], CRUSH_ITEM_NONE);

	down_read(&osdc->lock);
	submit_request(req, sp, false);
	up_read(&osdc->lock);

	/* a sub-read sent to the old map's OSD fails, and frees the split */
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	for (i = 0; i < sp->num_subs; i++) {
		if (test_osd(sp->subs[i].req) != now.osds[sp->subs[i].shard]) {
			KUNIT_FAIL(test, "sub %d to osd %d, not %d", i,
				   test_osd(sp->subs[i].req),
				   now.osds[sp->subs[i].shard]);
			test_put(test, req);
			return;
		}
	}
	test_split_replies(test, req, -1);
	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_EXPECT_EQ(test, req->r_result, 3 * TEST_CHUNK);
	test_put(test, req);
}

/* A sparse read and a plain op in one reply */
static void sparse_plain_receive_test(struct kunit *test)
{
	static const struct ceph_sparse_extent ext[] = { { 1024, 1000 } };
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	u8 *wire = kunit_kzalloc(test, 4 * TEST_CHUNK, GFP_KERNEL);
	struct ceph_osd_request *req;
	u32 lens[2];
	int j;

	KUNIT_ASSERT_NOT_NULL(test, wire);
	lens[0] = test_sparse_wire(wire, ext, 1);
	lens[1] = 30;
	for (j = 0; j < 30; j++)
		wire[lens[0] + j] = 0xa0 + j;

	req = test_multi_read(test, osdc, CEPH_OSD_OP_SPARSE_READ,
			      2 * TEST_CHUNK);
	test_receive(test, req, lens, wire, lens[0] + lens[1]);
	KUNIT_EXPECT_TRUE(test, completion_done(&req->r_completion));
	KUNIT_ASSERT_EQ(test, req->r_ops[0].extent.sparse_ext_cnt, 1);
	KUNIT_EXPECT_EQ(test, req->r_ops[0].extent.sparse_ext[0].off, 1024);
	test_check_sparse(test, test_pages(req, 0), 0, ext, 1);
	test_check_tail(test, req, wire, lens[0], 30);
	test_put(test, req);
}

/* Objects o0, o1, ... in the PG of o0 of @pool, up to @n: how many. */
static int test_pg_objects(struct ceph_osd_client *osdc, s64 pool,
			   char (*names)[16], int n, u32 *seed)
{
	struct ceph_osds acting;
	struct ceph_pg pgid;
	char name[16];
	int i, found = 0;

	for (i = 0; i < 256 && found < n; i++) {
		snprintf(name, sizeof(name), "o%d", i);
		test_acting(osdc, pool, name, &pgid, &acting);
		if (!i)
			*seed = pgid.seed;
		if (pgid.seed == *seed)
			strscpy(names[found++], name, sizeof(names[0]));
	}
	return found;
}

/*
 * Four objects of a PG of TEST_POOL_REP that is migrating to
 * TEST_POOL_DST, in object order, and reads of them sent in another order.
 */
struct test_migration {
	struct kunit *test;
	struct ceph_osd_client *osdc;
	char names[4][16];
	struct ceph_osd_request_target t[4];
	struct ceph_hobject_id hoids[4];
	struct ceph_osd_request *reqs[4];
	u64 tids[4];
};

static void test_migration_done(void *arg)
{
	struct test_migration *tm = arg;
	int i;

	for (i = 0; i < 4; i++) {
		if (tm->reqs[i])
			test_put(tm->test, tm->reqs[i]);
		target_destroy(&tm->t[i]);
	}
}

/* Fill @tm's targets and object ids from its names. */
static void test_migration_hoids(struct test_migration *tm)
{
	struct ceph_pg_pool_info *pi;
	int i;

	pi = ceph_pg_pool_by_id(tm->osdc->osdmap, TEST_POOL_REP);
	for (i = 0; i < 4; i++) {
		struct ceph_osd_request_target *t = &tm->t[i];

		target_destroy(t);
		target_init(t);
		ceph_oid_printf(&t->target_oid, "%s", tm->names[i]);
		t->target_oloc.pool = TEST_POOL_REP;
		__ceph_object_locator_to_pg(pi, &t->target_oid,
					    &t->target_oloc, &t->pgid);
		hoid_fill_from_target(&tm->hoids[i], t);
	}
}

static struct test_migration *__test_migration(struct kunit *test, bool known)
{
	static const int send_order[] = { 2, 0, 3, 1 };
	struct test_migration *tm = kunit_kzalloc(test, sizeof(*tm),
						  GFP_KERNEL);
	struct test_osdmap *map = ceph_kunit_osdmap_dup(test, &client_map);
	char names[4][16];
	int rank[4] = {};
	u32 seed;
	int i, j;

	KUNIT_ASSERT_NOT_NULL(test, tm);
	tm->test = test;
	tm->osdc = test_osdc(test, &client_map);
	KUNIT_ASSERT_EQ(test, test_pg_objects(tm->osdc, TEST_POOL_REP,
					      tm->names, 4, &seed), 4);
	for (i = 0; i < 4; i++)
		target_init(&tm->t[i]);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							test_migration_done,
							tm), 0);

	/* put the objects in order */
	test_migration_hoids(tm);
	for (i = 0; i < 4; i++) {
		for (j = 0; j < 4; j++) {
			if (hoid_compare(&tm->hoids[j], &tm->hoids[i]) < 0)
				rank[i]++;
		}
	}
	memcpy(names, tm->names, sizeof(names));
	for (i = 0; i < 4; i++)
		strscpy(tm->names[rank[i]], names[i], sizeof(names[0]));
	test_migration_hoids(tm);

	map->pools[0].migration_target = TEST_POOL_DST;
	map->pools[0].num_migrating_pgs = 1;
	map->pools[0].migrating_pgs[0] = seed;
	map->pools[3].migration_src = TEST_POOL_REP;
	map->pools[3].migration_root = TEST_POOL_REP;
	if (known)
		test_apply_map(test, tm->osdc, map);

	for (i = 0; i < 4; i++) {
		int k = send_order[i];

		tm->reqs[k] = test_read(test, tm->osdc, TEST_POOL_REP,
					tm->names[k], CEPH_OSD_OP_READ, 0, 100,
					0);
		ceph_osdc_start_request(tm->osdc, tm->reqs[k]);
		tm->tids[k] = tm->reqs[k]->r_tid;
		KUNIT_ASSERT_EQ(test, tm->reqs[k]->r_t.target_oloc.pool,
				TEST_POOL_REP);
	}
	return tm;
}

static struct test_migration *test_migration(struct kunit *test)
{
	return __test_migration(test, true);
}

/* The pool a new read of object @i of @tm goes to */
static s64 test_route_new(struct kunit *test, struct test_migration *tm,
			  int i)
{
	struct ceph_osd_request *req;
	s64 pool;

	req = test_read(test, tm->osdc, TEST_POOL_REP, tm->names[i],
			CEPH_OSD_OP_READ, 0, 100, 0);
	ceph_osdc_start_request(tm->osdc, req);
	pool = req->r_t.target_oloc.pool;
	test_put(test, req);
	return pool;
}

/*
 * A migration redirect moves the PG's watermark forward only, and resends
 * the requests for the objects it passed, and the redirected one; the
 * other requests stay.  A request that is resent keeps its tid: the source
 * may have applied it, and the target knows what was applied to an object
 * that it was given by the requests' ids.
 */
static void migration_redirect_test(struct kunit *test)
{
	struct test_migration *tm = test_migration(test);
	int i;

	/* objects 0 has migrated */
	test_reply(test, tm->reqs[0], 0, NULL, NULL, &tm->hoids[1]);
	KUNIT_EXPECT_EQ(test, tm->reqs[0]->r_t.target_oloc.pool,
			TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, tm->reqs[0]->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, tm->reqs[1]->r_attempts, 1);
	KUNIT_EXPECT_EQ(test, tm->reqs[2]->r_attempts, 1);
	KUNIT_EXPECT_EQ(test, test_route_new(test, tm, 0), TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, test_route_new(test, tm, 1), TEST_POOL_REP);

	/* objects 1 and 2 too */
	test_reply(test, tm->reqs[2], 0, NULL, NULL, &tm->hoids[3]);
	KUNIT_EXPECT_EQ(test, tm->reqs[1]->r_t.target_oloc.pool,
			TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, tm->reqs[2]->r_t.target_oloc.pool,
			TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, tm->reqs[1]->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, tm->reqs[2]->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, tm->reqs[3]->r_attempts, 1);
	KUNIT_EXPECT_EQ(test, tm->reqs[3]->r_t.target_oloc.pool,
			TEST_POOL_REP);

	/* a late redirect with a lower watermark doesn't take it back */
	test_reply(test, tm->reqs[3], 0, NULL, NULL, &tm->hoids[1]);
	KUNIT_EXPECT_EQ(test, tm->reqs[3]->r_t.target_oloc.pool,
			TEST_POOL_REP);
	KUNIT_EXPECT_EQ(test, tm->reqs[3]->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, test_route_new(test, tm, 2), TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, test_route_new(test, tm, 1), TEST_POOL_DST);

	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ_MSG(test, tm->reqs[i]->r_tid, tm->tids[i],
				    "request %d", i);
}

/*
 * A PG finishes migrating, and the monitors have the pools' requests sent
 * again.  A request in flight goes to the source once more, which answers
 * it from its log if it had applied it; if not, the source redirects it and
 * it goes to the target with the tid it has.  A request made after that
 * epoch goes straight to the target, and so does one still at the source
 * when another map comes.
 */
static void migration_forced_resend_test(struct kunit *test)
{
	struct test_migration *tm = test_migration(test);
	struct ceph_osd_client *osdc = tm->osdc;
	struct test_osdmap *map = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_pg_pool_info *pi;
	u32 seed;
	int i;

	pi = ceph_pg_pool_by_id(osdc->osdmap, TEST_POOL_REP);
	seed = pi->migrating_pgs[0];
	map->pools[0].migration_target = TEST_POOL_DST;
	map->pools[0].lowest_migrated_pg = 0;	/* every PG has migrated */
	map->pools[3].migration_src = TEST_POOL_REP;
	map->pools[3].migration_root = TEST_POOL_REP;
	map->pools[0].last_force_resend = osdc->osdmap->epoch + 1;
	map->pools[3].last_force_resend = osdc->osdmap->epoch + 1;
	test_apply_map(test, osdc, map);
	pi = ceph_pg_pool_by_id(osdc->osdmap, TEST_POOL_REP);
	KUNIT_ASSERT_TRUE(test, has_pg_migrated(pi, seed));

	for (i = 0; i < 4; i++) {
		KUNIT_EXPECT_EQ_MSG(test, tm->reqs[i]->r_t.target_oloc.pool,
				    TEST_POOL_REP, "request %d", i);
		KUNIT_EXPECT_EQ_MSG(test, tm->reqs[i]->r_attempts, 2,
				    "request %d", i);
		KUNIT_EXPECT_EQ_MSG(test, tm->reqs[i]->r_tid, tm->tids[i],
				    "request %d", i);
	}

	/* the source had not applied request 0 and redirects it */
	test_reply(test, tm->reqs[0], 0, NULL, NULL, &tm->hoids[1]);
	KUNIT_EXPECT_EQ(test, tm->reqs[0]->r_t.target_oloc.pool,
			TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, tm->reqs[0]->r_attempts, 3);
	KUNIT_EXPECT_EQ(test, tm->reqs[0]->r_tid, tm->tids[0]);

	/*
	 * A map that does not force the resend sends what is still at the
	 * source to where the PG is, as Objecter does.
	 */
	map->pools[2].min_size = 5;
	test_apply_map(test, osdc, map);
	KUNIT_EXPECT_EQ(test, tm->reqs[1]->r_t.target_oloc.pool,
			TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, tm->reqs[1]->r_attempts, 3);
	KUNIT_EXPECT_EQ(test, tm->reqs[1]->r_tid, tm->tids[1]);
	KUNIT_EXPECT_EQ(test, test_route_new(test, tm, 1), TEST_POOL_DST);
}

/*
 * A read goes to a replica of a PG that is migrating as of any other PG.
 * A replica that redirects it (an OSD with ceph pull request 72783 fails it
 * with -EAGAIN instead, and the primary redirects it) moves the watermark
 * for all of the PG's requests: those for the objects it passed are resent
 * with the read that was redirected, each with the tid it had.
 */
static void migration_redirect_balance_read_test(struct kunit *test)
{
	struct test_migration *tm = test_migration(test);
	struct ceph_osd_request *rreq = NULL;
	u64 tid;
	int i;

	/* a read of object 0 on a replica, the last request sent */
	for (i = 0; i < 64; i++) {
		rreq = test_read(test, tm->osdc, TEST_POOL_REP, tm->names[0],
				 CEPH_OSD_OP_READ, 0, 100,
				 CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(tm->osdc, rreq);
		if (rreq->r_t.used_replica)
			break;
		test_put(test, rreq);
		rreq = NULL;
	}
	KUNIT_ASSERT_NOT_NULL(test, rreq);
	KUNIT_ASSERT_NE(test, test_osd(rreq), test_osd(tm->reqs[1]));
	tid = rreq->r_tid;

	/* objects 0, 1 and 2 have migrated */
	test_reply(test, rreq, 0, NULL, NULL, &tm->hoids[3]);
	KUNIT_EXPECT_EQ(test, rreq->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, rreq->r_tid, tid);
	KUNIT_EXPECT_EQ(test, rreq->r_attempts, 2);
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ(test, tm->reqs[i]->r_t.target_oloc.pool,
				TEST_POOL_DST);
		KUNIT_EXPECT_EQ(test, tm->reqs[i]->r_tid, tm->tids[i]);
		KUNIT_EXPECT_EQ(test, tm->reqs[i]->r_attempts, 2);
	}
	KUNIT_EXPECT_EQ(test, tm->reqs[3]->r_tid, tm->tids[3]);
	KUNIT_EXPECT_EQ(test, tm->reqs[3]->r_attempts, 1);
	KUNIT_EXPECT_EQ(test, tm->reqs[3]->r_t.target_oloc.pool,
			TEST_POOL_REP);
	test_put(test, rreq);
}

/*
 * An OSD can redirect a request before the client has the osdmap in which
 * the PG migrates.  The client's reads from replicas are still on other
 * OSDs then: they are resent with the requests on the primary, for the
 * watermark that the redirect brought.
 */
static void migration_redirect_ahead_test(struct kunit *test)
{
	struct test_migration *tm = __test_migration(test, false);
	struct ceph_osd_request *rreq = NULL;
	u64 tid;
	int i;

	for (i = 0; i < 64; i++) {
		rreq = test_read(test, tm->osdc, TEST_POOL_REP, tm->names[0],
				 CEPH_OSD_OP_READ, 0, 100,
				 CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(tm->osdc, rreq);
		if (rreq->r_t.used_replica)
			break;
		test_put(test, rreq);
		rreq = NULL;
	}
	KUNIT_ASSERT_NOT_NULL(test, rreq);
	KUNIT_ASSERT_NE(test, test_osd(rreq), test_osd(tm->reqs[1]));
	tid = rreq->r_tid;

	/* objects 0, 1 and 2 have migrated, the primary says */
	test_reply(test, tm->reqs[1], 0, NULL, NULL, &tm->hoids[3]);
	KUNIT_EXPECT_EQ(test, rreq->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, rreq->r_tid, tid);
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ(test, tm->reqs[i]->r_attempts, 2);
		KUNIT_EXPECT_EQ(test, tm->reqs[i]->r_tid, tm->tids[i]);
	}
	KUNIT_EXPECT_EQ(test, tm->reqs[3]->r_attempts, 1);
	test_put(test, rreq);
}

/* A write of 100 bytes to @oid */
static struct ceph_osd_request *test_write(struct kunit *test,
					   struct ceph_osd_client *osdc,
					   s64 pool, const char *oid)
{
	struct ceph_osd_request *req;
	struct page **pages;

	req = ceph_osdc_alloc_request(osdc, NULL, 1, false, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);
	ceph_oid_printf(&req->r_base_oid, "%s", oid);
	req->r_base_oloc.pool = pool;
	req->r_flags = CEPH_OSD_FLAG_WRITE;
	osd_req_op_extent_init(req, 0, CEPH_OSD_OP_WRITE, 0, 100, 0, 0);
	pages = ceph_alloc_page_vector(1, GFP_KERNEL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	osd_req_op_extent_osd_data_pages(req, 0, pages, 100, 0, false, true);
	KUNIT_ASSERT_EQ(test, ceph_osdc_alloc_messages(req, GFP_KERNEL), 0);
	return req;
}

/*
 * A write for an object that has migrated waits while the pool it goes to
 * is full, and is sent when that pool has room again: looking only at the
 * pool it came from would send the write to the full pool.
 */
static void migration_full_target_test(struct kunit *test)
{
	struct test_migration *tm = test_migration(test);
	struct ceph_osd_client *osdc = tm->osdc;
	struct test_osdmap *map = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_pg_pool_info *pi;
	struct ceph_osd_request *req;

	/* object 0 has migrated */
	test_reply(test, tm->reqs[0], 0, NULL, NULL, &tm->hoids[1]);

	/* the pool it is in now is full, the one it came from is not */
	pi = ceph_pg_pool_by_id(osdc->osdmap, TEST_POOL_REP);
	KUNIT_ASSERT_EQ(test, pi->num_migrating_pgs, 1);
	map->pools[0].migration_target = TEST_POOL_DST;
	map->pools[0].num_migrating_pgs = 1;
	map->pools[0].migrating_pgs[0] = pi->migrating_pgs[0];
	map->pools[3].migration_src = TEST_POOL_REP;
	map->pools[3].migration_root = TEST_POOL_REP;
	map->pools[3].flags = CEPH_POOL_FLAG_FULL;
	test_apply_map(test, osdc, map);

	req = test_write(test, osdc, TEST_POOL_REP, tm->names[0]);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_EXPECT_TRUE(test, req->r_t.paused);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 0);

	map->pools[3].flags = 0;
	test_apply_map(test, osdc, map);
	KUNIT_EXPECT_FALSE(test, req->r_t.paused);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 1);
	test_put(test, req);

	/* and it waits for the pool it was made for, as it always has */
	map->pools[0].flags = CEPH_POOL_FLAG_FULL;
	test_apply_map(test, osdc, map);
	req = test_write(test, osdc, TEST_POOL_REP, tm->names[0]);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_EXPECT_TRUE(test, req->r_t.paused);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 0);
	/* also through a map that changes nothing for it */
	test_apply_map(test, osdc, map);
	KUNIT_EXPECT_TRUE(test, req->r_t.paused);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 0);
	map->pools[0].flags = 0;
	test_apply_map(test, osdc, map);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 1);
	test_put(test, req);

	/* and the pool it goes to, also through a map */
	map->pools[3].flags = CEPH_POOL_FLAG_FULL;
	test_apply_map(test, osdc, map);
	req = test_write(test, osdc, TEST_POOL_REP, tm->names[0]);
	ceph_osdc_start_request(osdc, req);
	test_apply_map(test, osdc, map);
	KUNIT_EXPECT_TRUE(test, req->r_t.paused);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 0);
	test_put(test, req);
}

/*
 * With abort_on_full, a write for an object that has migrated fails with
 * -ENOSPC when only the pool it goes to is full: the one in flight as the
 * pool fills and the one submitted after.  A write for an object that is
 * still in the source pool is sent.
 */
static void migration_full_target_abort_test(struct kunit *test)
{
	struct test_migration *tm = test_migration(test);
	struct ceph_osd_client *osdc = tm->osdc;
	struct test_osdmap *map = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_pg_pool_info *pi;
	struct ceph_osd_request *req, *req2;

	osdc->client->options->flags |= CEPH_OPT_ABORT_ON_FULL;
	/* object 0 has migrated */
	test_reply(test, tm->reqs[0], 0, NULL, NULL, &tm->hoids[1]);
	req = test_write(test, osdc, TEST_POOL_REP, tm->names[0]);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_ASSERT_EQ(test, req->r_attempts, 1);

	pi = ceph_pg_pool_by_id(osdc->osdmap, TEST_POOL_REP);
	map->pools[0].migration_target = TEST_POOL_DST;
	map->pools[0].num_migrating_pgs = 1;
	map->pools[0].migrating_pgs[0] = pi->migrating_pgs[0];
	map->pools[3].migration_src = TEST_POOL_REP;
	map->pools[3].migration_root = TEST_POOL_REP;
	map->pools[3].flags = CEPH_POOL_FLAG_FULL;
	test_apply_map(test, osdc, map);
	down_write(&osdc->lock);
	ceph_osdc_abort_on_full(osdc);	/* as ceph_osdc_handle_map() does */
	up_write(&osdc->lock);
	flush_workqueue(osdc->completion_wq);
	KUNIT_EXPECT_EQ(test, req->r_result, -ENOSPC);
	ceph_osdc_put_request(req);

	req = test_write(test, osdc, TEST_POOL_REP, tm->names[0]);
	ceph_osdc_start_request(osdc, req);
	flush_workqueue(osdc->completion_wq);
	KUNIT_EXPECT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, req->r_result, -ENOSPC);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 0);
	ceph_osdc_put_request(req);

	req2 = test_write(test, osdc, TEST_POOL_REP, tm->names[3]);
	ceph_osdc_start_request(osdc, req2);
	KUNIT_EXPECT_EQ(test, req2->r_t.target_oloc.pool, TEST_POOL_REP);
	KUNIT_EXPECT_EQ(test, req2->r_attempts, 1);
	test_put(test, req2);
}

/* A copy of @hoid as a reply decodes it, for the client to own */
static struct ceph_hobject_id *test_hoid_dup(struct kunit *test,
					     const struct ceph_hobject_id *hoid)
{
	struct ceph_hobject_id *dup = kzalloc_obj(*dup, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dup);
	*dup = *hoid;
	dup->key = NULL;
	dup->key_len = 0;
	dup->nspace = NULL;
	dup->nspace_len = 0;
	dup->oid = kmemdup(hoid->oid, hoid->oid_len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dup->oid);
	return dup;
}

/*
 * Without memory to keep a PG's first watermark, the redirected request
 * fails with -ENOMEM rather than going back to the source to be
 * redirected again, and the other requests stay where they are.
 */
static void migration_wm_nomem_test(struct kunit *test)
{
	struct test_migration *tm = test_migration(test);
	struct ceph_osd_client *osdc = tm->osdc;
	struct ceph_osd_request *req = tm->reqs[0];
	struct ceph_hobject_id *wm = test_hoid_dup(test, &tm->hoids[1]);

	down_write(&osdc->lock);
	handle_migration_redirect(osdc, req->r_osd, &req->r_t.spgid.pgid, wm,
				  NULL, req->r_tid);
	up_write(&osdc->lock);
	flush_workqueue(osdc->completion_wq);

	KUNIT_EXPECT_EQ(test, req->r_result, -ENOMEM);
	KUNIT_EXPECT_EQ(test, tm->reqs[1]->r_tid, tm->tids[1]);
	KUNIT_EXPECT_EQ(test, tm->reqs[2]->r_tid, tm->tids[2]);
	KUNIT_EXPECT_EQ(test, test_route_new(test, tm, 0), TEST_POOL_REP);
}

/*
 * A PG merge in the pool that a finished migration sends requests to.  The
 * merge target is on the merge source's OSDs (pgp_num is reduced first),
 * which drop requests for the source, so the request moves only because
 * the monitors force a resend in that pool (last_force_op_resend_prenautilus).
 */
static void migration_merge_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc;
	struct ceph_osd_request *req;
	struct ceph_osds acting, merged;
	struct ceph_pg pgid;
	char name[16];
	int i;

	tm->pools[0].migration_target = TEST_POOL_DST;
	tm->pools[3].migration_root = TEST_POOL_REP;
	tm->pools[3].pgp_num = 4;
	osdc = test_osdc(test, tm);
	for (i = 0; i < 256; i++) {
		snprintf(name, sizeof(name), "o%d", i);
		test_acting(osdc, TEST_POOL_DST, name, &pgid, &acting);
		if (pgid.seed == 7)
			break;
	}
	KUNIT_ASSERT_LT(test, i, 256);
	req = test_read(test, osdc, TEST_POOL_REP, name, CEPH_OSD_OP_READ, 0,
			100, 0);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_ASSERT_EQ(test, req->r_t.spgid.pgid.seed, 7);

	/* PG 7 merges into PG 3 */
	tm->pools[3].pg_num = 7;
	tm->pools[3].last_force_resend = osdc->osdmap->epoch + 1;
	test_apply_map(test, osdc, tm);
	test_acting(osdc, TEST_POOL_DST, name, &pgid, &merged);
	KUNIT_ASSERT_EQ(test, pgid.seed, 3);
	KUNIT_ASSERT_EQ(test, merged.primary, acting.primary);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, req->r_t.spgid.pgid.seed, 3);
	test_put(test, req);
}

/* Watches on the redirected OSD follow objects that have migrated. */
static void migration_linger_test(struct kunit *test)
{
	struct test_migration *tm = test_migration(test);
	struct ceph_osd_linger_request *lreq;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	u64 tid;

	lreq = test_watch(test, tm->osdc, TEST_POOL_REP, tm->names[0]);
	tid = test_linger_tid(lreq);
	KUNIT_EXPECT_EQ(test, lreq->t.target_oloc.pool, TEST_POOL_REP);

	test_reply(test, tm->reqs[1], 0, NULL, NULL, &tm->hoids[2]);
	test_acting(tm->osdc, TEST_POOL_DST, tm->names[0], &pgid, &acting);
	KUNIT_EXPECT_EQ(test, lreq->t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, lreq->osd->o_osd, acting.primary);
	KUNIT_EXPECT_GT(test, test_linger_tid(lreq), tid);
	test_unwatch(lreq);
}

/*
 * The object of a split read moves on to the other pool of a migration
 * while the sub-reads are out.  A redirect for another request of the PG
 * takes the sub-reads along with the requests for the objects that the
 * watermark passed: they are good only where they were planned and fail,
 * and the read goes to the pool that the object is in now.  A sub-read
 * that is redirected itself fails as well and leaves the watermark alone:
 * the read goes to the primary, whose redirect moves it.
 */
static void split_read_migration_redirect_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *reqs[4], *req;
	struct ceph_hobject_id hoids[4];
	struct ceph_ec_split *sp;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	char names[4][16];
	int ord[4] = { 0, 1, 2, 3 };
	u32 seed;
	int i, j;

	KUNIT_ASSERT_EQ(test, test_pg_objects(osdc, TEST_POOL_EC, names, 4,
					      &seed), 4);
	test_change_pg_migrating(tm, seed);
	test_apply_map(test, osdc, tm);
	test_acting(osdc, TEST_POOL_EC, names[0], &pgid, &acting);

	/* a read of each object on the primary; ord: the order they migrate in */
	for (i = 0; i < 4; i++) {
		reqs[i] = test_read(test, osdc, TEST_POOL_EC, names[i],
				    CEPH_OSD_OP_READ, 0, 1000, 0);
		ceph_osdc_start_request(osdc, reqs[i]);
		KUNIT_ASSERT_EQ(test, test_osd(reqs[i]), acting.primary);
		hoid_fill_from_target(&hoids[i], &reqs[i]->r_t);
	}
	for (i = 0; i < 4; i++)
		for (j = i + 1; j < 4; j++)
			if (hoid_compare(&hoids[ord[i]], &hoids[ord[j]]) > 0)
				swap(ord[i], ord[j]);

	/* a split read of the second object, then the first is redirected */
	req = test_read(test, osdc, TEST_POOL_EC, names[ord[1]],
			CEPH_OSD_OP_READ, 100, 3 * TEST_CHUNK,
			CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_NOT_NULL(test, req->r_ec_split);
	test_reply(test, reqs[ord[0]], -ENOENT, NULL, NULL, &hoids[ord[2]]);
	flush_workqueue(osdc->completion_wq);
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_EXPECT_FALSE(test, req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
	KUNIT_EXPECT_EQ(test, reqs[ord[1]]->r_t.target_oloc.pool,
			TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, reqs[ord[2]]->r_t.target_oloc.pool,
			TEST_POOL_EC);
	test_put(test, req);

	/* a split read of the third object: a shard redirects its sub-read */
	req = test_read(test, osdc, TEST_POOL_EC, names[ord[2]],
			CEPH_OSD_OP_READ, 100, 3 * TEST_CHUNK,
			CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	test_reply(test, sp->subs[0].req, -ENOENT, NULL, NULL,
		   &hoids[ord[3]]);
	test_sub_reply(test, sp, 1, -1, U32_MAX);
	flush_workqueue(osdc->completion_wq);
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_EC);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	KUNIT_EXPECT_EQ(test, reqs[ord[2]]->r_t.target_oloc.pool,
			TEST_POOL_EC);
	test_reply(test, req, -ENOENT, NULL, NULL, &hoids[ord[3]]);
	KUNIT_EXPECT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_EXPECT_EQ(test, reqs[ord[2]]->r_t.target_oloc.pool,
			TEST_POOL_DST);
	test_put(test, req);

	for (i = 0; i < 4; i++)
		test_put(test, reqs[i]);
}

/*
 * A single-chunk read for a PG that is migrating is a direct read of its
 * shard, as for any other PG.  Redirected to a replicated pool by the
 * migration, it goes to the primary there, as a plain read: OSDs fail EC
 * direct reads on pools without EC optimizations with -EOPNOTSUPP.
 */
static void direct_read_migration_redirect_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *reqs[2], *req;
	struct ceph_hobject_id hoids[2];
	struct ceph_osds acting;
	struct ceph_pg pgid;
	char names[2][16];
	u32 seed;
	int i;

	KUNIT_ASSERT_EQ(test, test_pg_objects(osdc, TEST_POOL_EC, names, 2,
					      &seed), 2);
	tm->pools[1].migration_target = TEST_POOL_DST;
	tm->pools[1].num_migrating_pgs = 1;
	tm->pools[1].migrating_pgs[0] = seed;
	tm->pools[3].migration_src = TEST_POOL_EC;
	tm->pools[3].migration_root = TEST_POOL_EC;
	test_apply_map(test, osdc, tm);

	test_acting(osdc, TEST_POOL_EC, names[0], &pgid, &acting);
	for (i = 0; i < 2; i++) {
		reqs[i] = test_read(test, osdc, TEST_POOL_EC, names[i],
				    CEPH_OSD_OP_READ, TEST_CHUNK, 1000,
				    CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, reqs[i]);
		KUNIT_ASSERT_TRUE(test, reqs[i]->r_flags &
					CEPH_OSD_FLAG_EC_DIRECT_READ);
		hoid_fill_from_target(&hoids[i], &reqs[i]->r_t);
	}

	/* the object that sorts first is redirected */
	i = hoid_compare(&hoids[0], &hoids[1]) > 0;
	req = reqs[i];
	test_reply(test, req, -ENOENT, NULL, NULL, &hoids[!i]);
	test_acting(osdc, TEST_POOL_DST, names[i], &pgid, &acting);
	KUNIT_EXPECT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_EXPECT_FALSE(test, req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);

	for (i = 0; i < 2; i++)
		test_put(test, reqs[i]);
}

/*
 * A split read cancelled and released by its owner while its sub-reads
 * are out, as ceph_osdc_wait_request() leaves one when interrupted: the
 * sub-reads complete without touching the parent (KASAN).
 */
static void split_read_cancel_release_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req;
	struct ceph_ec_split *sp;

	req = test_split_read(test, osdc, CEPH_OSD_OP_READ);
	sp = req->r_ec_split;
	KUNIT_ASSERT_NOT_NULL(test, sp);
	/* the sub-reads are cancelled with it: nothing stays in flight */
	ceph_osdc_cancel_request(req);
	ceph_osdc_put_request(req);
	KUNIT_EXPECT_EQ(test, atomic_read(&osdc->num_requests), 0);
}

/* An object of @pool in a PG other than 0, and its PG */
static void test_pg_not_0(struct ceph_osd_client *osdc, s64 pool, char *name,
			  struct ceph_pg *pgid)
{
	struct ceph_osds acting;
	int i;

	for (i = 0; i < 64; i++) {
		snprintf(name, 16, "o%d", i);
		test_acting(osdc, pool, name, pgid, &acting);
		if (pgid->seed)
			return;
	}
}

/*
 * Whether the object's PG is migrating is kept for that PG, not for
 * last_pgid, which is PG 0 on a target's first calculation.  Otherwise,
 * with PG 0 migrating and the object's PG not, a single-chunk direct read
 * would go to the primary, and with PG 0 not migrating and the object's PG
 * migrating, a watch would be resent on an unrelated map change.
 */
static void pg_migrating_first_calc_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_linger_request *lreq;
	struct ceph_osd_request *req;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	char rep[16], ec[16];
	u64 tid;

	test_pg_not_0(osdc, TEST_POOL_REP, rep, &pgid);
	KUNIT_ASSERT_NE(test, pgid.seed, 0);
	tm->pools[0].migration_target = TEST_POOL_DST;
	tm->pools[0].num_migrating_pgs = 1;
	tm->pools[0].migrating_pgs[0] = pgid.seed;
	tm->pools[3].migration_src = TEST_POOL_REP;
	tm->pools[3].migration_root = TEST_POOL_REP;
	test_pg_not_0(osdc, TEST_POOL_EC, ec, &pgid);
	KUNIT_ASSERT_NE(test, pgid.seed, 0);
	tm->pools[1].migration_target = TEST_POOL_EC_ZONES;
	tm->pools[1].num_migrating_pgs = 1;
	tm->pools[1].migrating_pgs[0] = 0;
	tm->pools[2].migration_src = TEST_POOL_EC;
	tm->pools[2].migration_root = TEST_POOL_EC;
	test_apply_map(test, osdc, tm);

	test_acting(osdc, TEST_POOL_EC, ec, &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_EC, ec, CEPH_OSD_OP_READ,
			TEST_CHUNK, 1000, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.osds[1]);
	test_put(test, req);

	lreq = test_watch(test, osdc, TEST_POOL_REP, rep);
	tid = test_linger_tid(lreq);
	tm->pools[3].min_size = 1;		/* an unrelated change */
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_EQ(test, test_linger_tid(lreq), tid);
	test_unwatch(lreq);
}

/*
 * A pool migration beginning is a new interval though the acting set is
 * unchanged: a balanced read sent to a replica is resent, as the OSD drops
 * it.  Without the replica check it hung.
 */
static void replica_read_migration_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req = NULL;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i, attempts;

	test_acting(osdc, TEST_POOL_REP, "obj", &pgid, &acting);
	/* the read goes to a random replica, the primary some of the time */
	for (i = 0; i < 64; i++) {
		req = test_read(test, osdc, TEST_POOL_REP, "obj",
				CEPH_OSD_OP_READ, 0, 1000,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		if (req->r_t.used_replica)
			break;
		test_put(test, req);
		req = NULL;
	}
	KUNIT_ASSERT_NOT_NULL(test, req);
	attempts = req->r_attempts;

	tm->pools[0].migration_target = TEST_POOL_DST;
	tm->pools[0].num_migrating_pgs = 1;
	tm->pools[0].migrating_pgs[0] = pgid.seed;
	tm->pools[3].migration_src = TEST_POOL_REP;
	tm->pools[3].migration_root = TEST_POOL_REP;
	test_apply_map(test, osdc, tm);

	KUNIT_EXPECT_GT(test, req->r_attempts, attempts);
	test_put(test, req);
}

/*
 * Reads for a PG that is migrating go to replicas and EC shards as they do
 * for any other PG: the source's primary tells clients that an object has
 * moved on only once every replica has deleted it, and a replica that knows
 * it has moved on fails the read with -EAGAIN.  The PG starts a new
 * interval when it starts migrating, so a read in flight is sent again.
 */
static void migrating_pg_reads_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ceph_osd_request *req = NULL;
	struct ceph_osds acting;
	struct ceph_pg pgid;
	int i, replica = 0;

	/* a replicated pool: in flight on a replica as the PG starts */
	test_acting(osdc, TEST_POOL_REP, "obj", &pgid, &acting);
	for (i = 0; i < 64; i++) {
		req = test_read(test, osdc, TEST_POOL_REP, "obj",
				CEPH_OSD_OP_READ, 0, 1000,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		if (req->r_t.used_replica)
			break;
		test_put(test, req);
		req = NULL;
	}
	KUNIT_ASSERT_NOT_NULL(test, req);

	tm->pools[0].migration_target = TEST_POOL_DST;
	tm->pools[0].num_migrating_pgs = 1;
	tm->pools[0].migrating_pgs[0] = pgid.seed;
	tm->pools[3].migration_src = TEST_POOL_REP;
	tm->pools[3].migration_root = TEST_POOL_REP;
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 2);
	test_put(test, req);

	/* ... and sent while it migrates */
	for (i = 0; i < 64; i++) {
		req = test_read(test, osdc, TEST_POOL_REP, "obj",
				CEPH_OSD_OP_READ, 0, 1000,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		KUNIT_EXPECT_TRUE(test, req->r_flags &
				  CEPH_OSD_FLAG_BALANCE_READS);
		if (req->r_t.used_replica)
			replica++;
		test_put(test, req);
	}
	KUNIT_EXPECT_GT(test, replica, 0);

	/* an optimized EC pool: one chunk, then three */
	tm = ceph_kunit_osdmap_dup(test, &client_map);
	osdc = test_osdc(test, &client_map);
	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	test_change_pg_migrating(tm, pgid.seed);
	test_apply_map(test, osdc, tm);

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			TEST_CHUNK, 1000, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_TRUE(test, req->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);
	test_put(test, req);

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ, 0,
			3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_EXPECT_NOT_NULL(test, req->r_ec_split);
	test_put(test, req);

	/* the other PGs of the pool are read as before */
	for (i = 0; i < 64; i++) {
		char name[16];
		struct ceph_pg other;

		snprintf(name, sizeof(name), "obj%d", i);
		test_acting(osdc, TEST_POOL_EC, name, &other, &acting);
		if (other.seed != pgid.seed)
			break;
	}
	KUNIT_ASSERT_LT(test, i, 64);
	{
		char name[16];

		snprintf(name, sizeof(name), "obj%d", i);
		req = test_read(test, osdc, TEST_POOL_EC, name,
				CEPH_OSD_OP_READ, TEST_CHUNK, 1000,
				CEPH_OSD_FLAG_BALANCE_READS);
		ceph_osdc_start_request(osdc, req);
		KUNIT_EXPECT_EQ(test, test_osd(req), acting.osds[1]);
		KUNIT_EXPECT_TRUE(test, req->r_flags &
					CEPH_OSD_FLAG_EC_DIRECT_READ);
		test_put(test, req);
	}
}

/*
 * The pool format changes under a mount.  The monitors encode pg_pool_t for
 * a client with feature bit 54 as for an older one until the cluster's
 * upgrade to pools over zones is committed, and from that epoch on send the
 * full format.  With the old format the client takes pg_temp as it is
 * stored, primary first, and names the primary's place in it as the shard,
 * which the OSD corrects; with the full format it puts pg_temp back into
 * shard order.  The primary is the same OSD in both but at another place in
 * the acting set, and that sends the requests in flight again, with the
 * shard of the pool as read anew.
 */
static void pool_format_change_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *wreq, *rreq;
	struct ceph_osd_client *osdc;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	/* as for a client without the bit: no shards are named */
	tm->pools[1].v = 29;
	tm->pools[1].flags = CEPH_POOL_FLAG_EC_OPTIMIZATIONS;
	osdc = test_osdc(test, tm);
	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);

	/*
	 * Shard 0 has no OSD and shard 2 is the primary: pg_temp holds
	 * shards 0, 2 and 1, in that order.
	 */
	tm->num_pg_temp = 1;
	tm->pg_temp[0] = (struct test_pg_mapping){
		.pool = TEST_POOL_EC, .seed = pgid.seed, .len = 3,
		.osds = { CRUSH_ITEM_NONE, acting.osds[2], acting.osds[1] },
	};
	test_apply_map(test, osdc, tm);

	wreq = test_write(test, osdc, TEST_POOL_EC, "obj");
	ceph_osdc_start_request(osdc, wreq);
	rreq = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ,
			 TEST_CHUNK, 1000, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, rreq);
	KUNIT_ASSERT_EQ(test, test_osd(wreq), acting.osds[2]);
	KUNIT_ASSERT_EQ(test, wreq->r_t.spgid.shard, 1);
	KUNIT_ASSERT_EQ(test, test_osd(rreq), acting.osds[2]);
	KUNIT_ASSERT_EQ(test, rreq->r_t.spgid.shard, 1);

	tm->pools[1] = client_map.pools[1];
	test_apply_map(test, osdc, tm);

	KUNIT_EXPECT_EQ(test, wreq->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, test_osd(wreq), acting.osds[2]);
	KUNIT_EXPECT_EQ(test, wreq->r_t.spgid.shard, 2);
	/* shard 1 has the read's chunk: a direct read now */
	KUNIT_EXPECT_EQ(test, rreq->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, test_osd(rreq), acting.osds[1]);
	KUNIT_EXPECT_EQ(test, rreq->r_t.spgid.shard, 1);
	KUNIT_EXPECT_TRUE(test, rreq->r_flags & CEPH_OSD_FLAG_EC_DIRECT_READ);

	test_put(test, rreq);
	test_put(test, wreq);
}

/*
 * A pool that forces a resend (last_force_op_resend, which the monitors
 * also set on the optimized EC pools when the pool format changes), with
 * nothing else changed: a write is sent again, a direct read moves to the
 * primary and a split read's sub-reads fail with -EAGAIN, so that the read
 * is done by the primary.
 */
static void test_change_force_resend(struct test_osdmap *tm, u32 seed)
{
	/* test_interval_resend() applies it as the map after the first */
	tm->pools[1].last_force_resend = 2;
}

static void force_resend_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_request *req, *wreq;
	struct ceph_osds acting;
	struct ceph_pg pgid;

	test_interval_resend(test, "last_force_op_resend",
			     test_change_force_resend);

	test_acting(osdc, TEST_POOL_EC, "obj", &pgid, &acting);
	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ, 0,
			3 * TEST_CHUNK, CEPH_OSD_FLAG_BALANCE_READS);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_NOT_NULL(test, req->r_ec_split);
	wreq = test_write(test, osdc, TEST_POOL_EC, "obj");
	ceph_osdc_start_request(osdc, wreq);
	KUNIT_ASSERT_EQ(test, test_osd(wreq), acting.primary);

	test_change_force_resend(tm, pgid.seed);
	test_apply_map(test, osdc, tm);
	flush_workqueue(osdc->completion_wq);
	KUNIT_EXPECT_NULL(test, req->r_ec_split);
	KUNIT_EXPECT_EQ(test, test_osd(req), acting.primary);
	KUNIT_EXPECT_EQ(test, wreq->r_attempts, 2);
	KUNIT_EXPECT_EQ(test, test_osd(wreq), acting.primary);
	test_put(test, wreq);
	test_put(test, req);
}

/*
 * The force resend epoch of a cache tier that a request is sent to, as
 * the monitors set it when the tier's PGs merge: the request is sent
 * again, as Objecter does.
 */
static void tier_force_resend_test(struct kunit *test)
{
	struct test_osdmap *tm = ceph_kunit_osdmap_dup(test, &client_map);
	struct ceph_osd_client *osdc;
	struct ceph_osd_request *req;

	tm->pools[0].tier = TEST_POOL_DST;
	tm->pools[0].read_tier = TEST_POOL_DST;
	tm->pools[3].tier_of = TEST_POOL_REP;
	osdc = test_osdc(test, tm);

	req = test_read(test, osdc, TEST_POOL_REP, "obj", CEPH_OSD_OP_READ, 0,
			1000, 0);
	ceph_osdc_start_request(osdc, req);
	KUNIT_ASSERT_EQ(test, req->r_t.target_oloc.pool, TEST_POOL_DST);
	KUNIT_ASSERT_EQ(test, req->r_attempts, 1);

	tm->pools[3].last_force_resend = osdc->osdmap->epoch + 1;
	test_apply_map(test, osdc, tm);
	KUNIT_EXPECT_EQ(test, req->r_attempts, 2);
	test_put(test, req);
}

static struct kunit_case ceph_osd_client_test_cases[] = {
	KUNIT_CASE(ec_direct_read_pool_test),
	KUNIT_CASE(ec_direct_read_shard_test),
	KUNIT_CASE(ec_shard_bytes_test),
	KUNIT_CASE(ec_choose_read_shard_test),
	KUNIT_CASE(calc_migration_target_test),
	KUNIT_CASE(ec_split_versions_test),
	KUNIT_CASE(ec_split_assemble_test),
	KUNIT_CASE(ec_split_cursor_test),
	KUNIT_CASE(ec_split_assemble_cost_test),
	{}
};

static struct kunit_suite ceph_osd_client_test_suite = {
	.name = "ceph_osd_client",
	.test_cases = ceph_osd_client_test_cases,
};

static struct kunit_case ceph_osd_client_target_test_cases[] = {
	KUNIT_CASE(direct_read_target_test),
	KUNIT_CASE(direct_read_tier_test),
	KUNIT_CASE(localize_zone_test),
	KUNIT_CASE(balance_zones_test),
	KUNIT_CASE(direct_read_pg_change_test),
	KUNIT_CASE(direct_read_interval_test),
	KUNIT_CASE(stretch_zones_interval_test),
	KUNIT_CASE(replica_read_tier_test),
	KUNIT_CASE(replica_read_interval_test),
	KUNIT_CASE(replica_read_peering_crush_test),
	KUNIT_CASE(direct_read_migrating_test),
	KUNIT_CASE(split_read_interval_test),
	KUNIT_CASE(ec_optimizations_interval_test),
	KUNIT_CASE(pool_format_change_test),
	KUNIT_CASE(force_resend_test),
	KUNIT_CASE(tier_force_resend_test),
	{}
};

static struct kunit_suite ceph_osd_client_target_test_suite = {
	.name = "ceph_osd_client_target",
	.test_cases = ceph_osd_client_target_test_cases,
};

/*
 * A sub-read whose buffer can't be allocated is put by init_ec_split_sub(),
 * and not left in sub->req for ec_split_release() to put as well.
 */
static void split_sub_alloc_fail_test(struct kunit *test)
{
	struct ceph_osd_client *osdc = test_osdc(test, &client_map);
	struct ec_split_sub sub = { .shard = 0, .len = 1ULL << 34 };
	struct ceph_osd_request *req;

	req = test_read(test, osdc, TEST_POOL_EC, "obj", CEPH_OSD_OP_READ, 0,
			TEST_CHUNK, 0);
	KUNIT_EXPECT_EQ(test, init_ec_split_sub(req, &sub), -ENOMEM);
	/* left for ec_split_release(): both ops are there to be released */
	KUNIT_ASSERT_NOT_NULL(test, sub.req);
	ceph_osdc_put_request(sub.req);
	test_put(test, req);
}

static struct kunit_case ceph_osd_client_split_test_cases[] = {
	KUNIT_CASE(split_read_test),
	KUNIT_CASE(split_read_mismatch_test),
	KUNIT_CASE(split_read_enoent_test),
	KUNIT_CASE(split_read_error_test),
	KUNIT_CASE(split_read_cancel_test),
	KUNIT_CASE(split_read_sparse_test),
	KUNIT_CASE(split_read_sparse_many_test),
	KUNIT_CASE(split_read_sparse_bad_map_test),
	KUNIT_CASE(split_read_sparse_oversize_test),
	KUNIT_CASE(split_read_sparse_early_end_test),
	KUNIT_CASE(split_read_sparse_cancel_test),
	KUNIT_CASE(split_read_short_buffer_test),
	KUNIT_CASE(split_read_shard_order_test),
	KUNIT_CASE(split_read_short_object_test),
	KUNIT_CASE(split_read_v2_latch_test),
	KUNIT_CASE(split_read_truncate_test),
	KUNIT_CASE(split_read_abort_test),
	KUNIT_CASE(split_read_abort_finished_test),
	KUNIT_CASE(split_read_timeout_test),
	KUNIT_CASE(split_read_revoke_test),
	KUNIT_CASE(resend_revoke_test),
	KUNIT_CASE(handover_revoke_test),
	KUNIT_CASE(handover_move_test),
	KUNIT_CASE(handover_move_complete_test),
	KUNIT_CASE(handover_close_test),
	KUNIT_CASE(split_plan_rep_test),
	KUNIT_CASE(split_read_map_change_test),
	KUNIT_CASE(split_read_migration_test),
	KUNIT_CASE(version_read_test),
	KUNIT_CASE(split_read_cancel_release_test),
	KUNIT_CASE(split_read_opnotsupp_test),
	KUNIT_CASE(split_read_cancel_fallback_test),
	KUNIT_CASE(split_read_cancel_complete_test),
	KUNIT_CASE(split_sub_alloc_fail_test),
	{}
};

static struct kunit_suite ceph_osd_client_split_test_suite = {
	.name = "ceph_osd_client_split",
	.test_cases = ceph_osd_client_split_test_cases,
};

static struct kunit_case ceph_osd_client_reply_test_cases[] = {
	KUNIT_CASE(sparse_read_receive_test),
	KUNIT_CASE(multi_data_receive_test),
	KUNIT_CASE(sparse_plain_receive_test),
	{}
};

static struct kunit_suite ceph_osd_client_reply_test_suite = {
	.name = "ceph_osd_client_reply",
	.test_cases = ceph_osd_client_reply_test_cases,
};

static struct kunit_case ceph_osd_client_migration_test_cases[] = {
	KUNIT_CASE(migration_redirect_test),
	KUNIT_CASE(migration_forced_resend_test),
	KUNIT_CASE(migration_redirect_balance_read_test),
	KUNIT_CASE(migration_redirect_ahead_test),
	KUNIT_CASE(migration_full_target_test),
	KUNIT_CASE(migration_full_target_abort_test),
	KUNIT_CASE(migration_wm_nomem_test),
	KUNIT_CASE(migration_linger_test),
	KUNIT_CASE(direct_read_migration_redirect_test),
	KUNIT_CASE(split_read_migration_redirect_test),
	KUNIT_CASE(pg_migrating_first_calc_test),
	KUNIT_CASE(replica_read_migration_test),
	KUNIT_CASE(migrating_pg_reads_test),
	KUNIT_CASE(migration_merge_test),
	{}
};

static struct kunit_suite ceph_osd_client_migration_test_suite = {
	.name = "ceph_osd_client_migration",
	.test_cases = ceph_osd_client_migration_test_cases,
};

kunit_test_suites(&ceph_osd_client_test_suite,
		  &ceph_osd_client_target_test_suite,
		  &ceph_osd_client_split_test_suite,
		  &ceph_osd_client_reply_test_suite,
		  &ceph_osd_client_migration_test_suite);
