// main/pager_ring.c —— 定长字节环。详见 pager_ring.h。
#include "pager_ring.h"

#include <string.h>

void pager_ring_init(pager_ring_t *r, uint8_t *storage, size_t cap)
{
    r->buf = storage;
    r->cap = cap;
    r->head = 0;
    r->len = 0;
}

void pager_ring_clear(pager_ring_t *r)
{
    r->head = 0;
    r->len = 0;
}

size_t pager_ring_used(const pager_ring_t *r)
{
    return r->len;
}

size_t pager_ring_space(const pager_ring_t *r)
{
    return r->cap - r->len;
}

static void put(pager_ring_t *r, const uint8_t *src, size_t n)
{
    size_t tail = (r->head + r->len) % r->cap;
    size_t first = r->cap - tail;
    if (first > n) first = n;
    memcpy(r->buf + tail, src, first);
    if (n > first) memcpy(r->buf, src + first, n - first);
    r->len += n;
}

bool pager_ring_write2(pager_ring_t *r, const void *a, size_t alen, const void *b, size_t blen)
{
    if (a == NULL) alen = 0;
    if (b == NULL) blen = 0;
    if (alen > pager_ring_space(r) || blen > pager_ring_space(r) - alen) return false;
    if (alen) put(r, a, alen);
    if (blen) put(r, b, blen);
    return true;
}

size_t pager_ring_peek(const pager_ring_t *r, uint8_t *out, size_t max)
{
    size_t n = r->len < max ? r->len : max;
    size_t first = r->cap - r->head;
    if (first > n) first = n;
    memcpy(out, r->buf + r->head, first);
    if (n > first) memcpy(out + first, r->buf, n - first);
    return n;
}

void pager_ring_consume(pager_ring_t *r, size_t n)
{
    if (n >= r->len) {
        pager_ring_clear(r);
        return;
    }
    r->head = (r->head + n) % r->cap;
    r->len -= n;
}
