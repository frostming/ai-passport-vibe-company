// tests/test_pager_queue.c —— 条目队列（容量/优先级/去重）与 BLE 发送字节环。
#include <stdlib.h>

#include "pager_queue.h"
#include "pager_ring.h"
#include "pager_test.h"

static pager_item_t *mk(pager_item_kind_t kind, const char *id, const char *thread)
{
    pager_item_t *it = calloc(1, sizeof(*it));
    it->kind = kind;
    snprintf(it->id, sizeof(it->id), "%s", id);
    snprintf(it->thread, sizeof(it->thread), "%s", thread);
    snprintf(it->title, sizeof(it->title), "%s%s", id, thread);
    it->body = calloc(1, 1);
    return it;
}

static void test_priority_order(void)
{
    pager_queue_t q;
    pager_queue_init(&q);
    pager_queue_push(&q, mk(PAGER_ITEM_DONE, "", "d1"), NULL);
    pager_queue_push(&q, mk(PAGER_ITEM_APPROVAL, "a1", ""), NULL);
    pager_queue_push(&q, mk(PAGER_ITEM_DONE, "", "d2"), NULL);
    pager_queue_push(&q, mk(PAGER_ITEM_QUESTION, "q1", ""), NULL);
    // 期望：a1, q1（待决定 FIFO）, d2, d1（完成最新在前）
    CHECK_STR(pager_queue_at(&q, 0)->id, "a1");
    CHECK_STR(pager_queue_at(&q, 1)->id, "q1");
    CHECK_STR(pager_queue_at(&q, 2)->thread, "d2");
    CHECK_STR(pager_queue_at(&q, 3)->thread, "d1");
    CHECK_INT(pager_queue_actionable(&q), 2);
    pager_queue_clear_actionable(&q);
    CHECK_INT(q.count, 2);
    CHECK_STR(pager_queue_at(&q, 0)->thread, "d2");
    pager_queue_clear(&q);
    CHECK_INT(q.count, 0);
}

static void test_dedupe_keeps_uid_and_lock(void)
{
    pager_queue_t q;
    pager_queue_init(&q);
    uint32_t uid1 = 0, uid2 = 0;
    pager_queue_push(&q, mk(PAGER_ITEM_APPROVAL, "a1", ""), &uid1);
    pager_queue_at(&q, 0)->locked = true;
    pager_queue_at(&q, 0)->decision = PAGER_DECISION_ALLOW;
    CHECK_INT(pager_queue_push(&q, mk(PAGER_ITEM_APPROVAL, "a1", ""), &uid2), PQ_REPLACED);
    CHECK_INT(uid1, uid2);
    CHECK_INT(q.count, 1);
    CHECK(pager_queue_at(&q, 0)->locked);   // 重发不能解锁已发送的决定
    CHECK_INT(pager_queue_at(&q, 0)->decision, PAGER_DECISION_ALLOW);
    // 完成通知按 thread 去重，并移动到完成区最前
    pager_queue_push(&q, mk(PAGER_ITEM_DONE, "", "t1"), NULL);
    pager_queue_push(&q, mk(PAGER_ITEM_DONE, "", "t2"), NULL);
    CHECK_INT(pager_queue_push(&q, mk(PAGER_ITEM_DONE, "", "t1"), NULL), PQ_REPLACED);
    CHECK_INT(q.count, 3);
    CHECK_STR(pager_queue_at(&q, 1)->thread, "t1");
    pager_queue_clear(&q);
}

static void test_capacity(void)
{
    pager_queue_t q;
    pager_queue_init(&q);
    char id[8];
    for (int i = 0; i < 4; ++i) {
        snprintf(id, sizeof(id), "d%d", i);
        pager_queue_push(&q, mk(PAGER_ITEM_DONE, "", id), NULL);
    }
    for (int i = 0; i < 4; ++i) {
        snprintf(id, sizeof(id), "a%d", i);
        pager_queue_push(&q, mk(PAGER_ITEM_APPROVAL, id, ""), NULL);
    }
    CHECK_INT(q.count, PAGER_QUEUE_CAP);
    // 满：新审批淘汰最旧的完成通知 d0
    CHECK_INT(pager_queue_push(&q, mk(PAGER_ITEM_APPROVAL, "a4", ""), NULL), PQ_ADDED);
    CHECK_INT(q.evicted, 1);
    for (unsigned i = 0; i < q.count; ++i) {
        CHECK(strcmp(pager_queue_at(&q, i)->thread, "d0") != 0);
    }
    // 继续塞满审批，直到没有完成通知
    for (int i = 5; i < 8; ++i) {
        snprintf(id, sizeof(id), "a%d", i);
        pager_queue_push(&q, mk(PAGER_ITEM_APPROVAL, id, ""), NULL);
    }
    CHECK_INT(pager_queue_actionable(&q), 8);
    // 全是待决定条目：新条目被拒收，旧审批不被静默淘汰
    uint32_t uid = 99;
    CHECK_INT(pager_queue_push(&q, mk(PAGER_ITEM_APPROVAL, "a8", ""), &uid), PQ_DROPPED);
    CHECK_INT(uid, 0);
    CHECK_INT(pager_queue_push(&q, mk(PAGER_ITEM_DONE, "", "dx"), NULL), PQ_DROPPED);
    CHECK_INT(q.dropped, 2);
    CHECK(pager_queue_find_id(&q, "a0") == 0);
    CHECK(pager_queue_remove_uid(&q, pager_queue_at(&q, 0)->uid));
    CHECK(pager_queue_find_id(&q, "a0") < 0);
    CHECK(!pager_queue_remove_uid(&q, 12345));
    pager_queue_clear(&q);
}

static void test_ring_atomic_frames_and_wrap(void)
{
    uint8_t storage[10];
    pager_ring_t r;
    pager_ring_init(&r, storage, sizeof(storage));
    CHECK_INT(pager_ring_space(&r), 10);
    // 帧头 + payload 原子写入
    CHECK(pager_ring_write2(&r, "\x01\x00\x03", 3, "abc", 3));
    CHECK_INT(pager_ring_used(&r), 6);
    // 放不下整帧：一个字节都不写
    CHECK(!pager_ring_write2(&r, "\x01\x00\x03", 3, "xyz", 3));
    CHECK_INT(pager_ring_used(&r), 6);
    uint8_t out[16];
    CHECK_INT(pager_ring_peek(&r, out, 4), 4);
    CHECK(memcmp(out, "\x01\x00\x03" "a", 4) == 0);
    CHECK_INT(pager_ring_used(&r), 6);   // peek 不移除
    pager_ring_consume(&r, 4);
    // 跨越环尾的写入与读取
    CHECK(pager_ring_write2(&r, "123456", 6, NULL, 0));
    CHECK_INT(pager_ring_used(&r), 8);
    CHECK_INT(pager_ring_peek(&r, out, sizeof(out)), 8);
    CHECK(memcmp(out, "bc123456", 8) == 0);
    pager_ring_consume(&r, 100);
    CHECK_INT(pager_ring_used(&r), 0);
    CHECK(pager_ring_write2(&r, NULL, 0, "0123456789", 10));
    CHECK_INT(pager_ring_space(&r), 0);
    CHECK_INT(pager_ring_peek(&r, out, sizeof(out)), 10);
    CHECK(memcmp(out, "0123456789", 10) == 0);
    pager_ring_clear(&r);
    CHECK_INT(pager_ring_used(&r), 0);
}

int main(void)
{
    test_priority_order();
    test_dedupe_keeps_uid_and_lock();
    test_capacity();
    test_ring_atomic_frames_and_wrap();
    PAGER_TEST_DONE("test_pager_queue");
}
