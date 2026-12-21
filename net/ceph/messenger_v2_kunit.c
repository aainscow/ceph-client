// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for messenger v2, built into messenger_v2.c so that they can
 * call its static functions.
 */

#include <kunit/test.h>

#define TEST_EXTENT_PAGES	3

struct test_sparse_con {
	struct ceph_client client;
	struct ceph_options opt;
	struct ceph_connection con;
	int calls;
	char kbuf[64];
};

/* One extent of TEST_EXTENT_PAGES pages, then the end of the data */
static int test_sparse_read(struct ceph_connection *con,
			    struct ceph_msg_data_cursor *cursor, char **buf)
{
	struct test_sparse_con *tc = con->private;

	if (tc->calls++)
		return 0;
	cursor->sr_resid = TEST_EXTENT_PAGES * PAGE_SIZE;
	*buf = NULL;
	return TEST_EXTENT_PAGES * PAGE_SIZE;
}

static const struct ceph_connection_operations test_sparse_ops = {
	.sparse_read = test_sparse_read,
};

/*
 * A crc-mode reply whose data is one extent of three pages, revoked while
 * the extent's page @page is set up and none of it has come: what is left
 * to skip is that page and the epilogue.
 */
static void sparse_revoke_test(struct kunit *test)
{
	u32 len = TEST_EXTENT_PAGES * PAGE_SIZE;
	int page;

	for (page = 1; page <= TEST_EXTENT_PAGES; page++) {
		struct test_sparse_con *tc;
		struct ceph_connection *con;
		struct ceph_msg *msg;
		struct page **pages;
		int i, ret;

		tc = kunit_kzalloc(test, sizeof(*tc), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, tc);
		tc->client.options = &tc->opt;
		con = &tc->con;
		mutex_init(&con->mutex);
		con->msgr = &tc->client.msgr;
		con->ops = &test_sparse_ops;
		con->private = tc;

		msg = ceph_msg_new2(CEPH_MSG_OSD_OPREPLY, 0, 1, GFP_KERNEL,
				    false);
		KUNIT_ASSERT_NOT_NULL(test, msg);
		pages = ceph_alloc_page_vector(TEST_EXTENT_PAGES, GFP_KERNEL);
		KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
		ceph_msg_data_add_pages(msg, pages, len, 0, true);
		msg->hdr.data_len = cpu_to_le32(len);
		msg->sparse_read_total = len;
		con->in_msg = msg;

		mutex_lock(&con->mutex);
		ret = prepare_sparse_read_data(con);
		KUNIT_EXPECT_EQ(test, ret, len);
		for (i = 1; i < page; i++) {
			/* page i has come */
			iov_iter_advance(&con->v2.in_iter,
					 iov_iter_count(&con->v2.in_iter));
			KUNIT_EXPECT_EQ(test, prepare_sparse_read_cont(con), 0);
		}
		KUNIT_EXPECT_EQ(test, iov_iter_count(&con->v2.in_iter),
				PAGE_SIZE);

		revoke_at_prepare_sparse_data(con);
		KUNIT_EXPECT_EQ_MSG(test, iov_iter_count(&con->v2.in_iter),
				    (TEST_EXTENT_PAGES - page + 1) * PAGE_SIZE +
				    CEPH_EPILOGUE_PLAIN_LEN,
				    "revoked at page %d", page);
		mutex_unlock(&con->mutex);

		con->in_msg = NULL;
		ceph_msg_put(msg);
		kunit_kfree(test, tc);
	}
}

/*
 * A secure-mode reply revoked while its encrypted tail is read: the rest
 * is skipped, not decrypted, so the pages it was read into go with it.
 * They were kept for the next message, which warned and leaked them.
 */
static void secure_revoke_test(struct kunit *test)
{
	struct test_sparse_con *tc = kunit_kzalloc(test, sizeof(*tc),
						   GFP_KERNEL);
	struct ceph_connection *con;
	struct ceph_msg *msg;
	struct page **pages;

	KUNIT_ASSERT_NOT_NULL(test, tc);
	tc->client.options = &tc->opt;
	con = &tc->con;
	mutex_init(&con->mutex);
	con->msgr = &tc->client.msgr;
	con->v2.con_mode = CEPH_CON_MODE_SECURE;

	msg = ceph_msg_new2(CEPH_MSG_OSD_OPREPLY, 512, 1, GFP_KERNEL, false);
	KUNIT_ASSERT_NOT_NULL(test, msg);
	pages = ceph_alloc_page_vector(2, GFP_KERNEL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
	ceph_msg_data_add_pages(msg, pages, 2 * PAGE_SIZE, 0, true);
	msg->hdr.front_len = cpu_to_le32(512);
	msg->hdr.data_len = cpu_to_le32(2 * PAGE_SIZE);
	con->in_msg = msg;

	mutex_lock(&con->mutex);
	KUNIT_ASSERT_EQ(test, prepare_read_tail_secure(con), 0);
	KUNIT_ASSERT_NOT_NULL(test, con->v2.in_enc_pages);
	KUNIT_EXPECT_EQ(test, con->v2.in_state, IN_S_PREPARE_READ_ENC_PAGE);
	ceph_con_v2_revoke_incoming(con);
	KUNIT_EXPECT_NULL(test, con->v2.in_enc_pages);
	KUNIT_EXPECT_EQ(test, con->v2.in_enc_page_cnt, 0);
	mutex_unlock(&con->mutex);

	if (con->v2.in_enc_pages)
		ceph_release_page_vector(con->v2.in_enc_pages,
					 con->v2.in_enc_page_cnt);
	con->in_msg = NULL;
	ceph_msg_put(msg);
}

/* A sparse op's count, extents and length, then two extents */
static const struct {
	u32 len;
	bool buf;
} test_pieces[] = {
	{ 4, true }, { 32, true }, { 4, true },
	{ 2 * PAGE_SIZE + 100, false }, { PAGE_SIZE, false },
};

static int test_pieces_read(struct ceph_connection *con,
			    struct ceph_msg_data_cursor *cursor, char **buf)
{
	struct test_sparse_con *tc = con->private;
	int i = tc->calls++;

	if (i >= ARRAY_SIZE(test_pieces))
		return 0;
	if (test_pieces[i].buf) {
		*buf = tc->kbuf;
	} else {
		cursor->sr_resid = test_pieces[i].len;
		*buf = NULL;
	}
	return test_pieces[i].len;
}

static const struct ceph_connection_operations test_pieces_ops = {
	.sparse_read = test_pieces_read,
};

/*
 * A crc-mode sparse reply revoked half way through each piece it is
 * received in, buffers and pages: what is left to skip is the rest of the
 * data and the epilogue.
 */
static void sparse_revoke_pieces_test(struct kunit *test)
{
	u32 data_len = 40 + 3 * PAGE_SIZE + 100;
	u32 extents = 3 * PAGE_SIZE + 100;
	int at, pieces = 7;	/* 3 buffers, pages of 4096, 4096, 100, 4096 */

	for (at = 0; at < pieces; at++) {
		struct test_sparse_con *tc;
		struct ceph_connection *con;
		struct ceph_msg *msg;
		struct page **pages;
		u32 done = 0, half;
		int i;

		tc = kunit_kzalloc(test, sizeof(*tc), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, tc);
		tc->client.options = &tc->opt;
		con = &tc->con;
		mutex_init(&con->mutex);
		con->msgr = &tc->client.msgr;
		con->ops = &test_pieces_ops;
		con->private = tc;

		msg = ceph_msg_new2(CEPH_MSG_OSD_OPREPLY, 0, 1, GFP_KERNEL,
				    false);
		KUNIT_ASSERT_NOT_NULL(test, msg);
		pages = ceph_alloc_page_vector(4, GFP_KERNEL);
		KUNIT_ASSERT_FALSE(test, IS_ERR(pages));
		ceph_msg_data_add_pages(msg, pages, extents, 0, true);
		msg->hdr.data_len = cpu_to_le32(data_len);
		msg->sparse_read_total = extents;
		con->in_msg = msg;

		mutex_lock(&con->mutex);
		KUNIT_ASSERT_GE(test, prepare_sparse_read_data(con), 0);
		for (i = 0; i < at; i++) {
			done += iov_iter_count(&con->v2.in_iter);
			iov_iter_advance(&con->v2.in_iter,
					 iov_iter_count(&con->v2.in_iter));
			KUNIT_ASSERT_GE(test, prepare_sparse_read_cont(con), 0);
		}
		half = iov_iter_count(&con->v2.in_iter) / 2;
		iov_iter_advance(&con->v2.in_iter, half);
		done += half;

		revoke_at_prepare_sparse_data(con);
		KUNIT_EXPECT_EQ_MSG(test, iov_iter_count(&con->v2.in_iter),
				    data_len - done + CEPH_EPILOGUE_PLAIN_LEN,
				    "revoked in piece %d", at);
		mutex_unlock(&con->mutex);

		con->in_msg = NULL;
		ceph_msg_put(msg);
		kunit_kfree(test, tc);
	}
}

/*
 * A secure-mode reply whose tail fits one page, revoked while its
 * epilogue is read: its page goes too, and the next tail starts clean.
 */
static void secure_revoke_epilogue_test(struct kunit *test)
{
	struct test_sparse_con *tc = kunit_kzalloc(test, sizeof(*tc),
						   GFP_KERNEL);
	struct ceph_connection *con;
	struct ceph_msg *msg;

	KUNIT_ASSERT_NOT_NULL(test, tc);
	tc->client.options = &tc->opt;
	con = &tc->con;
	mutex_init(&con->mutex);
	con->msgr = &tc->client.msgr;
	con->v2.con_mode = CEPH_CON_MODE_SECURE;

	msg = ceph_msg_new2(CEPH_MSG_OSD_OPREPLY, 100, 0, GFP_KERNEL, false);
	KUNIT_ASSERT_NOT_NULL(test, msg);
	msg->hdr.front_len = cpu_to_le32(100);
	con->in_msg = msg;

	mutex_lock(&con->mutex);
	KUNIT_ASSERT_EQ(test, prepare_read_tail_secure(con), 0);
	KUNIT_EXPECT_EQ(test, con->v2.in_state, IN_S_HANDLE_EPILOGUE);
	ceph_con_v2_revoke_incoming(con);
	KUNIT_EXPECT_NULL(test, con->v2.in_enc_pages);
	KUNIT_EXPECT_EQ(test, con->v2.in_enc_page_cnt, 0);

	/* the next message's tail */
	iov_iter_truncate(&con->v2.in_iter, 0);
	KUNIT_ASSERT_EQ(test, prepare_read_tail_secure(con), 0);
	KUNIT_EXPECT_NOT_NULL(test, con->v2.in_enc_pages);
	mutex_unlock(&con->mutex);

	if (con->v2.in_enc_pages)
		ceph_release_page_vector(con->v2.in_enc_pages,
					 con->v2.in_enc_page_cnt);
	con->in_msg = NULL;
	ceph_msg_put(msg);
}

static struct kunit_case ceph_msgr2_test_cases[] = {
	KUNIT_CASE(sparse_revoke_test),
	KUNIT_CASE(secure_revoke_test),
	KUNIT_CASE(sparse_revoke_pieces_test),
	KUNIT_CASE(secure_revoke_epilogue_test),
	{}
};

static struct kunit_suite ceph_msgr2_test_suite = {
	.name = "ceph_msgr2",
	.test_cases = ceph_msgr2_test_cases,
};

kunit_test_suite(ceph_msgr2_test_suite);
