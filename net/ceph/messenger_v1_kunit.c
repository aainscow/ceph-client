// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for messenger v1, built into messenger_v1.c so that they can
 * call its static functions.
 */

#include <kunit/test.h>

struct test_v1_con {
	struct ceph_client client;
	struct ceph_options opt;
	struct ceph_connection con;
};

static struct ceph_connection *test_v1_con(struct kunit *test)
{
	struct test_v1_con *tc = kunit_kzalloc(test, sizeof(*tc), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, tc);
	tc->client.options = &tc->opt;
	mutex_init(&tc->con.mutex);
	tc->con.msgr = &tc->client.msgr;
	tc->con.peer_features = CEPH_FEATURE_MSG_AUTH;
	return &tc->con;
}

/* A reply of @front_len front bytes and @data_len data bytes, being read */
static struct ceph_msg *test_v1_msg(struct kunit *test,
				    struct ceph_connection *con,
				    u32 front_len, u32 data_len)
{
	struct ceph_msg *msg;

	msg = ceph_msg_new2(CEPH_MSG_OSD_OPREPLY, front_len, 0, GFP_KERNEL,
			    false);
	KUNIT_ASSERT_NOT_NULL(test, msg);
	con->v1.in_hdr.front_len = cpu_to_le32(front_len);
	con->v1.in_hdr.middle_len = 0;
	con->v1.in_hdr.data_len = cpu_to_le32(data_len);
	con->v1.in_base_pos = sizeof(struct ceph_msg_header);
	msg->front.iov_len = 0;
	con->in_msg = msg;
	return msg;
}

/*
 * A reply revoked while it is read is skipped to its end: what is left of
 * the front, the data and the footer, not what has been read already.
 */
static void v1_revoke_test(struct kunit *test)
{
	struct ceph_connection *con = test_v1_con(test);
	int footer = sizeof(struct ceph_msg_footer);
	struct ceph_msg *msg;

	mutex_lock(&con->mutex);

	/* in the front */
	msg = test_v1_msg(test, con, 100, 4096);
	msg->front.iov_len = 40;
	ceph_con_v1_revoke_incoming(con);
	KUNIT_EXPECT_EQ(test, -con->v1.in_base_pos, 60 + 4096 + footer);
	con->in_msg = NULL;
	ceph_msg_put(msg);

	/* in the data */
	msg = test_v1_msg(test, con, 100, 4096);
	msg->front.iov_len = 100;
	con->v1.in_data_recvd = 1000;
	ceph_con_v1_revoke_incoming(con);
	KUNIT_EXPECT_EQ(test, -con->v1.in_base_pos, 4096 - 1000 + footer);
	con->in_msg = NULL;
	ceph_msg_put(msg);

	/* in the footer */
	msg = test_v1_msg(test, con, 100, 4096);
	msg->front.iov_len = 100;
	con->v1.in_data_recvd = 4096;
	con->v1.in_base_pos += 5;
	ceph_con_v1_revoke_incoming(con);
	KUNIT_EXPECT_EQ(test, -con->v1.in_base_pos, footer - 5);
	con->in_msg = NULL;
	ceph_msg_put(msg);

	mutex_unlock(&con->mutex);
}

/*
 * A message that was revoked, or a connection that faulted, while a
 * sparse read's extents were read into the OSD's buffer: the next message
 * starts afresh rather than go on reading into that buffer.
 */
static void v1_sparse_kvec_test(struct kunit *test)
{
	struct ceph_connection *con = test_v1_con(test);
	u8 *buf = kunit_kzalloc(test, 32, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	mutex_lock(&con->mutex);
	con->v1.in_sr_kvec.iov_base = buf;
	con->v1.in_sr_kvec.iov_len = 8;
	con->v1.in_sr_len = 32;
	con->v1.in_data_recvd = 8;
	prepare_read_message(con);
	KUNIT_EXPECT_NULL(test, con->v1.in_sr_kvec.iov_base);
	KUNIT_EXPECT_EQ(test, con->v1.in_sr_kvec.iov_len, 0);
	KUNIT_EXPECT_EQ(test, con->v1.in_sr_len, 0);
	KUNIT_EXPECT_EQ(test, con->v1.in_data_recvd, 0);
	mutex_unlock(&con->mutex);
}

static struct kunit_case ceph_msgr1_test_cases[] = {
	KUNIT_CASE(v1_revoke_test),
	KUNIT_CASE(v1_sparse_kvec_test),
	{}
};

static struct kunit_suite ceph_msgr1_test_suite = {
	.name = "ceph_msgr1",
	.test_cases = ceph_msgr1_test_cases,
};

kunit_test_suite(ceph_msgr1_test_suite);
