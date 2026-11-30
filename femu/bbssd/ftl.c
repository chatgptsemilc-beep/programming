#include "ftl.h"

//#define FEMU_DEBUG_FTL

static void *ftl_thread(void *arg);

static inline bool should_gc(struct ssd *ssd)
{
    return (ssd->lm.free_line_cnt <= ssd->sp.gc_thres_lines);
}

static inline bool should_gc_high(struct ssd *ssd)
{
    return (ssd->lm.free_line_cnt <= ssd->sp.gc_thres_lines_high);
}


/* CDFTL: CMT hash function */
static unsigned int cdftl_cmt_hash(uint64_t lpn)
{
    return lpn % CDFTL_CMT_BUCKETS;
}

/* CDFTL: CMT lookup */
static struct cdftl_cmt_entry *
cdftl_cmt_lookup(struct ssd *ssd, uint64_t lpn)
{
    struct cdftl *cd = &ssd->cdftl;
    unsigned int h = cdftl_cmt_hash(lpn);

    struct cdftl_cmt_entry *entry = cd->cmt_hash[h];

    while (entry) {
        if (entry->lpn == lpn) {
            return entry;
        }

        entry = entry->hash_next;
    }

    return NULL;
}

/* CDFTL: Move CMT entry to MRU */
static void cdftl_cmt_touch(struct ssd *ssd,
                            struct cdftl_cmt_entry *entry)
{
    struct cdftl *cd = &ssd->cdftl;

    QTAILQ_REMOVE(&cd->cmt_lru, entry, lru_entry);
    QTAILQ_INSERT_TAIL(&cd->cmt_lru, entry, lru_entry);
}

/* CDFTL: Insert CMT entry */
static void cdftl_cmt_insert(struct ssd *ssd,
                             uint64_t lpn,
                             struct ppa ppa,
                             bool dirty)
{
    struct cdftl *cd = &ssd->cdftl;
    unsigned int h = cdftl_cmt_hash(lpn);
    struct cdftl_cmt_entry *entry;

    entry = cdftl_cmt_lookup(ssd, lpn);

    if (entry) {
        entry->ppa = ppa;
        entry->dirty = entry->dirty || dirty;
        cdftl_cmt_touch(ssd, entry);
        return;
    }

    assert(cd->cache_used < cd->cache_capacity);

    entry = g_malloc0(sizeof(*entry));

    entry->lpn = lpn;
    entry->ppa = ppa;
    entry->dirty = dirty;

    entry->hash_next = cd->cmt_hash[h];
    cd->cmt_hash[h] = entry;

    QTAILQ_INSERT_TAIL(&cd->cmt_lru, entry, lru_entry);

    cd->cmt_count++;
    cd->cache_used++;
}

/* CDFTL: Remove CMT entry */
static void cdftl_cmt_remove(struct ssd *ssd,
                             struct cdftl_cmt_entry *entry)
{
    struct cdftl *cd = &ssd->cdftl;
    unsigned int h = cdftl_cmt_hash(entry->lpn);

    struct cdftl_cmt_entry **cur = &cd->cmt_hash[h];

    while (*cur && *cur != entry) {
        cur = &(*cur)->hash_next;
    }

    assert(*cur == entry);

    *cur = entry->hash_next;

    QTAILQ_REMOVE(&cd->cmt_lru, entry, lru_entry);

    cd->cmt_count--;
    cd->cache_used--;

    g_free(entry);
}


/* CDFTL: CTP hash function */
static unsigned int cdftl_ctp_hash(uint64_t tvpn)
{
    return tvpn % CDFTL_CTP_BUCKETS;
}

/* CDFTL: CTP lookup */
static struct cdftl_ctp_entry *
cdftl_ctp_lookup(struct ssd *ssd, uint64_t tvpn)
{
    struct cdftl *cd = &ssd->cdftl;
    unsigned int h = cdftl_ctp_hash(tvpn);

    struct cdftl_ctp_entry *entry = cd->ctp_hash[h];

    while (entry) {
        if (entry->tvpn == tvpn) {
            return entry;
        }

        entry = entry->hash_next;
    }

    return NULL;
}

/* CDFTL: Move CTP entry to MRU */
static void cdftl_ctp_touch(struct ssd *ssd,
                            struct cdftl_ctp_entry *entry)
{
    struct cdftl *cd = &ssd->cdftl;

    QTAILQ_REMOVE(&cd->ctp_lru, entry, lru_entry);
    QTAILQ_INSERT_TAIL(&cd->ctp_lru, entry, lru_entry);
}

/* CDFTL: Insert CTP entry */
static struct cdftl_ctp_entry *
cdftl_ctp_insert(struct ssd *ssd, uint64_t tvpn,
                 const struct ppa *mappings)
{
    struct cdftl *cd = &ssd->cdftl;
    unsigned int h = cdftl_ctp_hash(tvpn);
    struct cdftl_ctp_entry *entry;

    entry = cdftl_ctp_lookup(ssd, tvpn);

    if (entry) {
        cdftl_ctp_touch(ssd, entry);
        return entry;
    }

    assert(tvpn < CDFTL_GTD_SIZE);
    assert(cd->cache_used + CDFTL_ENTRIES_PER_PAGE
           <= cd->cache_capacity);

    entry = g_malloc0(sizeof(*entry));

    entry->tvpn = tvpn;

    memcpy(entry->mappings, mappings,
           sizeof(entry->mappings));

    entry->hash_next = cd->ctp_hash[h];
    cd->ctp_hash[h] = entry;

    QTAILQ_INSERT_TAIL(&cd->ctp_lru, entry, lru_entry);

    cd->ctp_count++;
    cd->cache_used += CDFTL_ENTRIES_PER_PAGE;

    cd->gtd[tvpn].location = CDFTL_LOC_CTP;

    return entry;
}

/* CDFTL: Remove CTP entry */
static void cdftl_ctp_remove(struct ssd *ssd,
                             struct cdftl_ctp_entry *entry)
{
    struct cdftl *cd = &ssd->cdftl;
    unsigned int h = cdftl_ctp_hash(entry->tvpn);

    struct cdftl_ctp_entry **cur = &cd->ctp_hash[h];

    assert(!cd->gtd[entry->tvpn].dirty);

    while (*cur && *cur != entry) {
        cur = &(*cur)->hash_next;
    }

    assert(*cur == entry);

    *cur = entry->hash_next;

    QTAILQ_REMOVE(&cd->ctp_lru, entry, lru_entry);

    cd->ctp_count--;
    cd->cache_used -= CDFTL_ENTRIES_PER_PAGE;

    cd->gtd[entry->tvpn].location = CDFTL_LOC_FLASH;

    g_free(entry);
}


/* CDFTL: Convert TPPN to translation page */
static struct cdftl_map_page *
cdftl_get_map_page(struct ssd *ssd, uint64_t tppn)
{
    int ppb = ssd->sp.pgs_per_blk;

    assert(tppn <
           (uint64_t)CDFTL_MAP_BLOCKS * ppb);

    int blk = tppn / ppb;
    int pg = tppn % ppb;

    return &ssd->cdftl.map_blocks[blk].pages[pg];
}

/* CDFTL: Translation flash timing */
static void cdftl_map_delay(struct ssd *ssd, int cmd)
{
    struct cdftl *cd = &ssd->cdftl;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    uint64_t lat = 0;

    switch (cmd) {
    case NAND_READ:
        lat = ssd->sp.pg_rd_lat;
        break;

    case NAND_WRITE:
        lat = ssd->sp.pg_wr_lat;
        break;

    case NAND_ERASE:
        lat = ssd->sp.blk_er_lat;
        break;
    }

    if (cd->map_next_avail_time < now) {
        cd->map_next_avail_time = now;
    }

    cd->map_next_avail_time += lat;
}


/* CDFTL: Read translation page */
static void cdftl_map_read(struct ssd *ssd,
                           uint64_t tvpn,
                           struct ppa *mappings)
{
    struct cdftl *cd = &ssd->cdftl;
    uint64_t tppn;

    assert(tvpn < CDFTL_GTD_SIZE);

    tppn = cd->gtd[tvpn].tppn;

    /* Translation page has never been written */
    if (tppn == CDFTL_INVALID_TPPN) {
        for (int i = 0; i < CDFTL_ENTRIES_PER_PAGE; i++) {
            mappings[i].ppa = UNMAPPED_PPA;
        }

        return;
    }

    struct cdftl_map_page *pg =
        cdftl_get_map_page(ssd, tppn);

    assert(pg->status == PG_VALID);
    assert(pg->tvpn == tvpn);

    memcpy(mappings, pg->mappings,
           sizeof(pg->mappings));

    cd->stats.map_reads++;

    cdftl_map_delay(ssd, NAND_READ);
}


/* CDFTL: Invalidate old translation page */
static void cdftl_map_invalidate(struct ssd *ssd,
                                 uint64_t tppn)
{
    if (tppn == CDFTL_INVALID_TPPN) {
        return;
    }

    int b = tppn / ssd->sp.pgs_per_blk;

    struct cdftl_map_block *blk =
        &ssd->cdftl.map_blocks[b];

    struct cdftl_map_page *pg =
        cdftl_get_map_page(ssd, tppn);

    assert(pg->status == PG_VALID);
    assert(blk->vpc > 0);

    pg->status = PG_INVALID;

    blk->vpc--;
    blk->ipc++;
}


/* CDFTL: Allocate a free translation block */
static int cdftl_map_alloc_block(struct ssd *ssd)
{
    struct cdftl *cd = &ssd->cdftl;

    for (int b = 0; b < CDFTL_MAP_BLOCKS; b++) {

        struct cdftl_map_block *blk =
            &cd->map_blocks[b];

        if (b == cd->map_write_block) {
            continue;
        }

        if (blk->wp == 0 &&
            blk->vpc == 0 &&
            blk->ipc == 0) {

            assert(cd->map_free_blocks > 0);

            cd->map_free_blocks--;

            return b;
        }
    }

    return -1;
}


/* CDFTL: Translation block garbage collection */
static int cdftl_map_gc(struct ssd *ssd)
{
    struct cdftl *cd = &ssd->cdftl;
    int ppb = ssd->sp.pgs_per_blk;

    int victim = -1;
    int max_invalid = 0;
    int dest;

    /* Select victim with most invalid pages */
    for (int b = 0; b < CDFTL_MAP_BLOCKS; b++) {

        struct cdftl_map_block *blk =
            &cd->map_blocks[b];

        if (blk->wp != ppb) {
            continue;
        }

        if (blk->ipc > max_invalid) {
            victim = b;
            max_invalid = blk->ipc;
        }
    }

    if (victim == -1) {
        return -1;
    }

    /* Allocate destination block */
    dest = cdftl_map_alloc_block(ssd);

    if (dest == -1) {
        return -1;
    }

    struct cdftl_map_block *src_blk =
        &cd->map_blocks[victim];

    struct cdftl_map_block *dst_blk =
        &cd->map_blocks[dest];

    /* Copy valid translation pages */
    for (int p = 0; p < ppb; p++) {

        struct cdftl_map_page *src =
            &src_blk->pages[p];

        if (src->status != PG_VALID) {
            continue;
        }

        uint64_t tvpn = src->tvpn;

        struct cdftl_map_page *dst =
            &dst_blk->pages[dst_blk->wp];

        uint64_t new_tppn =
            (uint64_t)dest * ppb + dst_blk->wp;

        struct cdftl_ctp_entry *ctp =
            cdftl_ctp_lookup(ssd, tvpn);

        struct cdftl_cmt_entry *cmt;

        /* Use updated cached translation page */
        if (ctp) {
            memcpy(dst->mappings, ctp->mappings,
                   sizeof(dst->mappings));
        } else {
            memcpy(dst->mappings, src->mappings,
                   sizeof(dst->mappings));

            cd->stats.map_gc_reads++;
            cdftl_map_delay(ssd, NAND_READ);
        }

        /* Merge dirty CMT mappings */
        QTAILQ_FOREACH(cmt, &cd->cmt_lru, lru_entry) {

            if (cmt->dirty &&
                cmt->lpn / CDFTL_ENTRIES_PER_PAGE
                == tvpn) {

                int offset =
                    cmt->lpn % CDFTL_ENTRIES_PER_PAGE;

                dst->mappings[offset] = cmt->ppa;

                if (ctp) {
                    ctp->mappings[offset] = cmt->ppa;
                }

                cmt->dirty = false;
            }
        }

        dst->tvpn = tvpn;
        dst->status = PG_VALID;

        dst_blk->wp++;
        dst_blk->vpc++;

        /* Update GTD */
        cd->gtd[tvpn].tppn = new_tppn;
        cd->gtd[tvpn].dirty = false;

        cd->stats.map_gc_writes++;

        cdftl_map_delay(ssd, NAND_WRITE);
    }

    /* Erase victim block */
    for (int p = 0; p < ppb; p++) {

        struct cdftl_map_page *pg =
            &src_blk->pages[p];

        pg->status = PG_FREE;
        pg->tvpn = INVALID_LPN;

        for (int e = 0;
             e < CDFTL_ENTRIES_PER_PAGE; e++) {

            pg->mappings[e].ppa = UNMAPPED_PPA;
        }
    }

    src_blk->wp = 0;
    src_blk->vpc = 0;
    src_blk->ipc = 0;
    src_blk->erase_cnt++;

    cd->map_free_blocks++;

    cd->stats.map_erases++;

    cdftl_map_delay(ssd, NAND_ERASE);

    /* Continue writing in destination block */
    cd->map_write_block = dest;

    return 0;
}


/* CDFTL: Write translation page */
static void cdftl_map_write(struct ssd *ssd,
                            uint64_t tvpn,
                            const struct ppa *mappings)
{
    struct cdftl *cd = &ssd->cdftl;
    int ppb = ssd->sp.pgs_per_blk;

    assert(tvpn < CDFTL_GTD_SIZE);

    /* Preserve latest mappings before possible map GC */
    struct ppa snapshot[CDFTL_ENTRIES_PER_PAGE];

    struct cdftl_cmt_entry *cached;

    memcpy(snapshot, mappings, sizeof(snapshot));

    QTAILQ_FOREACH(cached, &cd->cmt_lru, lru_entry) {

        if (cached->dirty &&
            cached->lpn / CDFTL_ENTRIES_PER_PAGE == tvpn) {

            int idx = cached->lpn % CDFTL_ENTRIES_PER_PAGE;

        snapshot[idx] = cached->ppa;
        }
    }

    struct cdftl_map_block *blk =
        &cd->map_blocks[cd->map_write_block];

    /* Current translation block is full */
    if (blk->wp >= ppb) {

        if (cd->map_free_blocks <=
            CDFTL_MAP_GC_THRESHOLD) {

            if (cdftl_map_gc(ssd) < 0) {
                ftl_err("CDFTL: Map GC failed\n");
                abort();
            }

        } else {

            int new_blk =
                cdftl_map_alloc_block(ssd);

            if (new_blk < 0) {
                ftl_err("CDFTL: No free map block\n");
                abort();
            }

            cd->map_write_block = new_blk;
        }
    }

    blk = &cd->map_blocks[cd->map_write_block];

    assert(blk->wp < ppb);

    uint64_t old_tppn = cd->gtd[tvpn].tppn;

    uint64_t new_tppn =
        (uint64_t)cd->map_write_block * ppb + blk->wp;

    struct cdftl_map_page *pg =
        &blk->pages[blk->wp];

    assert(pg->status == PG_FREE);

    /* Write new translation page */
    memcpy(pg->mappings, snapshot,
           sizeof(pg->mappings));

    /* Merge dirty CMT entries */
    struct cdftl_cmt_entry *cmt;

    struct cdftl_ctp_entry *ctp =
        cdftl_ctp_lookup(ssd, tvpn);

    QTAILQ_FOREACH(cmt, &cd->cmt_lru, lru_entry) {

        if (cmt->dirty &&
            cmt->lpn / CDFTL_ENTRIES_PER_PAGE
            == tvpn) {

            int offset =
                cmt->lpn % CDFTL_ENTRIES_PER_PAGE;

            pg->mappings[offset] = cmt->ppa;

            cmt->dirty = false;
        }
    }

    if (ctp) {
        memcpy(ctp->mappings, pg->mappings,
               sizeof(pg->mappings));
    }

    pg->tvpn = tvpn;
    pg->status = PG_VALID;

    blk->wp++;
    blk->vpc++;

    /* Invalidate previous translation page */
    cdftl_map_invalidate(ssd, old_tppn);

    /* Update GTD */
    cd->gtd[tvpn].tppn = new_tppn;
    cd->gtd[tvpn].dirty = false;

    cd->stats.map_writes++;

    cdftl_map_delay(ssd, NAND_WRITE);
}


/* CDFTL: Evict LRU CMT entry */
static void cdftl_cmt_evict(struct ssd *ssd)
{
    struct cdftl *cd = &ssd->cdftl;

    struct cdftl_cmt_entry *victim =
        QTAILQ_FIRST(&cd->cmt_lru);

    if (!victim) {
        return;
    }

    uint64_t tvpn =
        victim->lpn / CDFTL_ENTRIES_PER_PAGE;

    int offset =
        victim->lpn % CDFTL_ENTRIES_PER_PAGE;

    if (victim->dirty) {

        struct cdftl_ctp_entry *ctp =
            cdftl_ctp_lookup(ssd, tvpn);

        if (ctp) {

            ctp->mappings[offset] = victim->ppa;

            cd->gtd[tvpn].dirty = true;

        } else {

            struct ppa mappings[
                CDFTL_ENTRIES_PER_PAGE];

            cdftl_map_read(ssd, tvpn, mappings);

            mappings[offset] = victim->ppa;

            cdftl_map_write(ssd, tvpn, mappings);
        }
    }

    cdftl_cmt_remove(ssd, victim);
}


/* CDFTL: Evict LRU CTP entry */
static void cdftl_ctp_evict(struct ssd *ssd)
{
    struct cdftl *cd = &ssd->cdftl;

    struct cdftl_ctp_entry *victim =
        QTAILQ_FIRST(&cd->ctp_lru);

    if (!victim) {
        return;
    }

    uint64_t tvpn = victim->tvpn;

    if (cd->gtd[tvpn].dirty) {

        cdftl_map_write(
            ssd,
            tvpn,
            victim->mappings);
    }

    cdftl_ctp_remove(ssd, victim);
}


/* CDFTL: Reserve shared cache space */
static void cdftl_reserve_space(struct ssd *ssd,
                                 int units)
{
    struct cdftl *cd = &ssd->cdftl;

    assert(units <= cd->cache_capacity);

    while (cd->cache_used + units >
           cd->cache_capacity) {

        if (units >= CDFTL_ENTRIES_PER_PAGE) {

            if (cd->cmt_count > 0) {
                cdftl_cmt_evict(ssd);
            } else {
                cdftl_ctp_evict(ssd);
            }

        } else {

            if (cd->ctp_count > 0) {
                cdftl_ctp_evict(ssd);
            } else {
                cdftl_cmt_evict(ssd);
            }
        }
    }
}


/* CDFTL: Fetch-in (Algorithm 3.1) */
static struct ppa cdftl_fetch_in(struct ssd *ssd,
                                 uint64_t lpn)
{
    struct cdftl *cd = &ssd->cdftl;

    uint64_t tvpn = lpn / CDFTL_ENTRIES_PER_PAGE;
    int offset = lpn % CDFTL_ENTRIES_PER_PAGE;

    struct cdftl_cmt_entry *cmt;
    struct cdftl_ctp_entry *ctp;
    struct ppa ppa;

    assert(lpn < (uint64_t)ssd->sp.tt_pgs);
    assert(tvpn < CDFTL_GTD_SIZE);

    cd->stats.lookup_count++;

    /* Case 1: CMT hit */
    cmt = cdftl_cmt_lookup(ssd, lpn);

    if (cmt) {
        cd->stats.cmt_hits++;

        cdftl_cmt_touch(ssd, cmt);

        return cmt->ppa;
    }

    /* Case 2: CMT miss, CTP hit */
    ctp = cdftl_ctp_lookup(ssd, tvpn);

    if (ctp) {
        cd->stats.ctp_hits++;

        ppa = ctp->mappings[offset];

        cdftl_ctp_touch(ssd, ctp);

        cdftl_reserve_space(ssd, 1);

        cdftl_cmt_insert(ssd, lpn, ppa, false);

        return ppa;
    }

    /* Case 3: CMT miss, CTP miss */
    cd->stats.cache_misses++;

    struct ppa mappings[CDFTL_ENTRIES_PER_PAGE];

    /* Reserve space before reading flash */
    cdftl_reserve_space(
        ssd,
        CDFTL_ENTRIES_PER_PAGE + 1);

    /* Read translation page */
    cdftl_map_read(ssd, tvpn, mappings);

    /* Merge updated CMT mappings */
    QTAILQ_FOREACH(cmt, &cd->cmt_lru, lru_entry) {
        if (cmt->dirty &&
            cmt->lpn / CDFTL_ENTRIES_PER_PAGE == tvpn) {

            int idx =
                cmt->lpn % CDFTL_ENTRIES_PER_PAGE;

            mappings[idx] = cmt->ppa;
        }
    }

    /* Insert translation page into CTP */
    ctp = cdftl_ctp_insert(ssd, tvpn, mappings);
        /* Transfer dirty mapping ownership to CTP */
    QTAILQ_FOREACH(cmt, &cd->cmt_lru, lru_entry) {
        if (cmt->dirty &&
            cmt->lpn / CDFTL_ENTRIES_PER_PAGE == tvpn) {

            cd->gtd[tvpn].dirty = true;
            cmt->dirty = false;
        }
    }
    /* Obtain requested mapping */
    ppa = ctp->mappings[offset];

    /* Insert mapping entry into CMT */
    cdftl_cmt_insert(ssd, lpn, ppa, false);

    return ppa;
}


/* CDFTL: Replace (Algorithm 3.2) */
static void cdftl_replace(struct ssd *ssd,
                          uint64_t lpn,
                          struct ppa new_ppa)
{
    struct cdftl *cd = &ssd->cdftl;

    uint64_t tvpn = lpn / CDFTL_ENTRIES_PER_PAGE;
    int offset = lpn % CDFTL_ENTRIES_PER_PAGE;

    struct cdftl_cmt_entry *cmt;
    struct cdftl_ctp_entry *ctp;

    assert(lpn < (uint64_t)ssd->sp.tt_pgs);
    assert(tvpn < CDFTL_GTD_SIZE);

    ctp = cdftl_ctp_lookup(ssd, tvpn);
    cmt = cdftl_cmt_lookup(ssd, lpn);

    /* Case 1: CTP hit */
    if (ctp) {

        ctp->mappings[offset] = new_ppa;

        cd->gtd[tvpn].dirty = true;

        cdftl_ctp_touch(ssd, ctp);

        /* Remove duplicated CMT entry */
        if (cmt) {
            cdftl_cmt_remove(ssd, cmt);
        }

        return;
    }

    /* Case 2: CTP miss, CMT hit */
    if (cmt) {

        cmt->ppa = new_ppa;
        cmt->dirty = true;

        cdftl_cmt_touch(ssd, cmt);

        return;
    }

    /* Case 3: CTP miss, CMT miss */
    struct ppa mappings[CDFTL_ENTRIES_PER_PAGE];

    cdftl_reserve_space(
        ssd,
        CDFTL_ENTRIES_PER_PAGE);

    /* Read translation page */
    cdftl_map_read(ssd, tvpn, mappings);

    /* Merge dirty CMT entries */
    QTAILQ_FOREACH(cmt, &cd->cmt_lru, lru_entry) {

        if (cmt->dirty &&
            cmt->lpn / CDFTL_ENTRIES_PER_PAGE
            == tvpn) {

            int idx =
                cmt->lpn % CDFTL_ENTRIES_PER_PAGE;

            mappings[idx] = cmt->ppa;
        }
    }
    /* Insert translation page */
    ctp = cdftl_ctp_insert(ssd, tvpn, mappings);

    /* Transfer dirty mapping ownership to CTP */
    QTAILQ_FOREACH(cmt, &cd->cmt_lru, lru_entry) {
        if (cmt->dirty &&
            cmt->lpn / CDFTL_ENTRIES_PER_PAGE == tvpn) {

            cd->gtd[tvpn].dirty = true;
            cmt->dirty = false;
        }
    }

    /* Update mapping */
    ctp->mappings[offset] = new_ppa;

    cd->gtd[tvpn].dirty = true;
}


/* CDFTL: Data GC mapping update */
static void cdftl_gc_update(struct ssd *ssd,
                            uint64_t lpn,
                            struct ppa new_ppa)
{
    struct cdftl *cd = &ssd->cdftl;

    uint64_t tvpn = lpn / CDFTL_ENTRIES_PER_PAGE;
    int offset = lpn % CDFTL_ENTRIES_PER_PAGE;

    struct cdftl_cmt_entry *cmt;
    struct cdftl_ctp_entry *ctp;

    assert(lpn < (uint64_t)ssd->sp.tt_pgs);
    assert(tvpn < CDFTL_GTD_SIZE);

    cmt = cdftl_cmt_lookup(ssd, lpn);
    ctp = cdftl_ctp_lookup(ssd, tvpn);

    /* Case 1: CMT hit */
    if (cmt) {

        cmt->ppa = new_ppa;

        if (ctp) {
            ctp->mappings[offset] = new_ppa;
            cd->gtd[tvpn].dirty = true;
            cmt->dirty = false;
        } else {
            cmt->dirty = true;
        }

        return;
    }

    /* Case 2: CMT miss, CTP hit */
    if (ctp) {

        ctp->mappings[offset] = new_ppa;

        cd->gtd[tvpn].dirty = true;

        return;
    }

    /* Case 3: CMT miss, CTP miss */
    struct ppa mappings[CDFTL_ENTRIES_PER_PAGE];

    cdftl_map_read(ssd, tvpn, mappings);

    mappings[offset] = new_ppa;

    cdftl_map_write(ssd, tvpn, mappings);
}


/* CDFTL: Print performance statistics */
static void cdftl_print_stats(struct ssd *ssd)
{
    struct cdftl *cd = &ssd->cdftl;
    struct cdftl_stats *st = &cd->stats;

    double cmt_hit_ratio = 0.0;
    double ctp_hit_ratio = 0.0;
    double total_hit_ratio = 0.0;

    double data_waf = 0.0;
    double total_waf = 0.0;

    if (st->lookup_count > 0) {

        cmt_hit_ratio =
            100.0 * st->cmt_hits /
            st->lookup_count;

        ctp_hit_ratio =
            100.0 * st->ctp_hits /
            st->lookup_count;

        total_hit_ratio =
            cmt_hit_ratio + ctp_hit_ratio;
    }

    if (st->host_data_writes > 0) {

        data_waf =
            (double)(st->host_data_writes +
                     st->gc_data_writes) /
            st->host_data_writes;

        total_waf =
            (double)(st->host_data_writes +
                     st->gc_data_writes +
                     st->map_writes +
                     st->map_gc_writes) /
            st->host_data_writes;
    }

    printf("\n========== CDFTL Statistics ==========\n");

    printf("Total Lookups       : %lu\n",
           (unsigned long)st->lookup_count);

    printf("CMT Hits            : %lu\n",
           (unsigned long)st->cmt_hits);

    printf("CTP Hits            : %lu\n",
           (unsigned long)st->ctp_hits);

    printf("Cache Misses        : %lu\n",
           (unsigned long)st->cache_misses);

    printf("CMT Hit Ratio       : %.2f%%\n",
           cmt_hit_ratio);

    printf("CTP Hit Ratio       : %.2f%%\n",
           ctp_hit_ratio);

    printf("Total Hit Ratio     : %.2f%%\n",
           total_hit_ratio);

    printf("CMT Entries         : %d\n",
           cd->cmt_count);

    printf("CTP Pages           : %d\n",
           cd->ctp_count);

    printf("Cache Usage         : %d / %d\n",
           cd->cache_used, cd->cache_capacity);

    printf("Host Data Writes    : %lu\n",
           (unsigned long)st->host_data_writes);

    printf("Data GC Writes      : %lu\n",
           (unsigned long)st->gc_data_writes);

    printf("Map Reads           : %lu\n",
           (unsigned long)st->map_reads);

    printf("Map Writes          : %lu\n",
           (unsigned long)st->map_writes);

    printf("Map GC Reads        : %lu\n",
           (unsigned long)st->map_gc_reads);

    printf("Map GC Writes       : %lu\n",
           (unsigned long)st->map_gc_writes);

    printf("Map Block Erases    : %lu\n",
           (unsigned long)st->map_erases);

    printf("Free Map Blocks     : %d\n",
           cd->map_free_blocks);

    printf("Data WAF            : %.4f\n",
           data_waf);

    printf("Total WAF           : %.4f\n",
           total_waf);

    printf("======================================\n");

    fflush(stdout);
}

/* CDFTL: Calculate mapping completion time */
static uint64_t cdftl_mapping_ready_time(
    struct ssd *ssd,
    uint64_t start_time,
    uint64_t previous_map_time)
{
    uint64_t current_map_time =
        ssd->cdftl.map_next_avail_time;

    /* No translation flash operation */
    if (current_map_time == previous_map_time) {
        return start_time;
    }

    return current_map_time > start_time ?
           current_map_time : start_time;
}

static inline struct ppa get_maptbl_ent(struct ssd *ssd, uint64_t lpn)
{
    struct ppa ppa = cdftl_fetch_in(ssd, lpn);

    /* Verify CDFTL mapping correctness */
    assert(ppa.ppa == ssd->maptbl[lpn].ppa);

    return ppa;
}

static inline void set_maptbl_ent(struct ssd *ssd, uint64_t lpn, struct ppa *ppa)
{
    assert(lpn < (uint64_t)ssd->sp.tt_pgs);

    /* Update CDFTL mapping */
    cdftl_replace(ssd, lpn, *ppa);

    /* Reference mapping for verification */
    ssd->maptbl[lpn] = *ppa;
}

static uint64_t ppa2pgidx(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    uint64_t pgidx;

    pgidx = ppa->g.ch  * spp->pgs_per_ch  + \
            ppa->g.lun * spp->pgs_per_lun + \
            ppa->g.pl  * spp->pgs_per_pl  + \
            ppa->g.blk * spp->pgs_per_blk + \
            ppa->g.pg;

    ftl_assert(pgidx < spp->tt_pgs);

    return pgidx;
}

static inline uint64_t get_rmap_ent(struct ssd *ssd, struct ppa *ppa)
{
    uint64_t pgidx = ppa2pgidx(ssd, ppa);

    return ssd->rmap[pgidx];
}

/* set rmap[page_no(ppa)] -> lpn */
static inline void set_rmap_ent(struct ssd *ssd, uint64_t lpn, struct ppa *ppa)
{
    uint64_t pgidx = ppa2pgidx(ssd, ppa);

    ssd->rmap[pgidx] = lpn;
}

static inline int victim_line_cmp_pri(pqueue_pri_t next, pqueue_pri_t curr)
{
    return (next > curr);
}

static inline pqueue_pri_t victim_line_get_pri(void *a)
{
    return ((struct line *)a)->vpc;
}

static inline void victim_line_set_pri(void *a, pqueue_pri_t pri)
{
    ((struct line *)a)->vpc = pri;
}

static inline size_t victim_line_get_pos(void *a)
{
    return ((struct line *)a)->pos;
}

static inline void victim_line_set_pos(void *a, size_t pos)
{
    ((struct line *)a)->pos = pos;
}

static void ssd_init_lines(struct ssd *ssd)
{
    struct ssdparams *spp = &ssd->sp;
    struct line_mgmt *lm = &ssd->lm;
    struct line *line;

    lm->tt_lines = spp->blks_per_pl;
    ftl_assert(lm->tt_lines == spp->tt_lines);
    lm->lines = g_malloc0(sizeof(struct line) * lm->tt_lines);

    QTAILQ_INIT(&lm->free_line_list);
    lm->victim_line_pq = pqueue_init(spp->tt_lines, victim_line_cmp_pri,
            victim_line_get_pri, victim_line_set_pri,
            victim_line_get_pos, victim_line_set_pos);
    QTAILQ_INIT(&lm->full_line_list);

    lm->free_line_cnt = 0;
    for (int i = 0; i < lm->tt_lines; i++) {
        line = &lm->lines[i];
        line->id = i;
        line->ipc = 0;
        line->vpc = 0;
        line->pos = 0;
        /* initialize all the lines as free lines */
        QTAILQ_INSERT_TAIL(&lm->free_line_list, line, entry);
        lm->free_line_cnt++;
    }

    ftl_assert(lm->free_line_cnt == lm->tt_lines);
    lm->victim_line_cnt = 0;
    lm->full_line_cnt = 0;
}

static void ssd_init_write_pointer(struct ssd *ssd)
{
    struct write_pointer *wpp = &ssd->wp;
    struct line_mgmt *lm = &ssd->lm;
    struct line *curline = NULL;

    curline = QTAILQ_FIRST(&lm->free_line_list);
    QTAILQ_REMOVE(&lm->free_line_list, curline, entry);
    lm->free_line_cnt--;

    /* wpp->curline is always our next-to-write super-block */
    wpp->curline = curline;
    wpp->ch = 0;
    wpp->lun = 0;
    wpp->pg = 0;
    wpp->blk = 0;
    wpp->pl = 0;
}

static inline void check_addr(int a, int max)
{
    ftl_assert(a >= 0 && a < max);
}

static struct line *get_next_free_line(struct ssd *ssd)
{
    struct line_mgmt *lm = &ssd->lm;
    struct line *curline = NULL;

    curline = QTAILQ_FIRST(&lm->free_line_list);
    if (!curline) {
        ftl_err("No free lines left in [%s] !!!!\n", ssd->ssdname);
        return NULL;
    }

    QTAILQ_REMOVE(&lm->free_line_list, curline, entry);
    lm->free_line_cnt--;
    return curline;
}

static void ssd_advance_write_pointer(struct ssd *ssd)
{
    struct ssdparams *spp = &ssd->sp;
    struct write_pointer *wpp = &ssd->wp;
    struct line_mgmt *lm = &ssd->lm;

    check_addr(wpp->ch, spp->nchs);
    wpp->ch++;
    if (wpp->ch == spp->nchs) {
        wpp->ch = 0;
        check_addr(wpp->lun, spp->luns_per_ch);
        wpp->lun++;
        /* in this case, we should go to next lun */
        if (wpp->lun == spp->luns_per_ch) {
            wpp->lun = 0;
            /* go to next page in the block */
            check_addr(wpp->pg, spp->pgs_per_blk);
            wpp->pg++;
            if (wpp->pg == spp->pgs_per_blk) {
                wpp->pg = 0;
                /* move current line to {victim,full} line list */
                if (wpp->curline->vpc == spp->pgs_per_line) {
                    /* all pgs are still valid, move to full line list */
                    ftl_assert(wpp->curline->ipc == 0);
                    QTAILQ_INSERT_TAIL(&lm->full_line_list, wpp->curline, entry);
                    lm->full_line_cnt++;
                } else {
                    ftl_assert(wpp->curline->vpc >= 0 && wpp->curline->vpc < spp->pgs_per_line);
                    /* there must be some invalid pages in this line */
                    ftl_assert(wpp->curline->ipc > 0);
                    pqueue_insert(lm->victim_line_pq, wpp->curline);
                    lm->victim_line_cnt++;
                }
                /* current line is used up, pick another empty line */
                check_addr(wpp->blk, spp->blks_per_pl);
                wpp->curline = NULL;
                wpp->curline = get_next_free_line(ssd);
                if (!wpp->curline) {
                    /* TODO */
                    abort();
                }
                wpp->blk = wpp->curline->id;
                check_addr(wpp->blk, spp->blks_per_pl);
                /* make sure we are starting from page 0 in the super block */
                ftl_assert(wpp->pg == 0);
                ftl_assert(wpp->lun == 0);
                ftl_assert(wpp->ch == 0);
                /* TODO: assume # of pl_per_lun is 1, fix later */
                ftl_assert(wpp->pl == 0);
            }
        }
    }
}

static struct ppa get_new_page(struct ssd *ssd)
{
    struct write_pointer *wpp = &ssd->wp;
    struct ppa ppa;
    ppa.ppa = 0;
    ppa.g.ch = wpp->ch;
    ppa.g.lun = wpp->lun;
    ppa.g.pg = wpp->pg;
    ppa.g.blk = wpp->blk;
    ppa.g.pl = wpp->pl;
    ftl_assert(ppa.g.pl == 0);

    return ppa;
}

static void check_params(struct ssdparams *spp)
{
    /*
     * we are using a general write pointer increment method now, no need to
     * force luns_per_ch and nchs to be power of 2
     */

    //ftl_assert(is_power_of_2(spp->luns_per_ch));
    //ftl_assert(is_power_of_2(spp->nchs));
}

static void ssd_init_params(struct ssdparams *spp, FemuCtrl *n)
{
    spp->secsz = n->bb_params.secsz; // 512
    spp->secs_per_pg = n->bb_params.secs_per_pg; // 8
    spp->pgs_per_blk = n->bb_params.pgs_per_blk; //256
    spp->blks_per_pl = n->bb_params.blks_per_pl; /* 256 16GB */
    spp->pls_per_lun = n->bb_params.pls_per_lun; // 1
    spp->luns_per_ch = n->bb_params.luns_per_ch; // 8
    spp->nchs = n->bb_params.nchs; // 8

    spp->pg_rd_lat = n->bb_params.pg_rd_lat;
    spp->pg_wr_lat = n->bb_params.pg_wr_lat;
    spp->blk_er_lat = n->bb_params.blk_er_lat;
    spp->ch_xfer_lat = n->bb_params.ch_xfer_lat;

    /* calculated values */
    spp->secs_per_blk = spp->secs_per_pg * spp->pgs_per_blk;
    spp->secs_per_pl = spp->secs_per_blk * spp->blks_per_pl;
    spp->secs_per_lun = spp->secs_per_pl * spp->pls_per_lun;
    spp->secs_per_ch = spp->secs_per_lun * spp->luns_per_ch;
    spp->tt_secs = spp->secs_per_ch * spp->nchs;

    spp->pgs_per_pl = spp->pgs_per_blk * spp->blks_per_pl;
    spp->pgs_per_lun = spp->pgs_per_pl * spp->pls_per_lun;
    spp->pgs_per_ch = spp->pgs_per_lun * spp->luns_per_ch;
    spp->tt_pgs = spp->pgs_per_ch * spp->nchs;

    spp->blks_per_lun = spp->blks_per_pl * spp->pls_per_lun;
    spp->blks_per_ch = spp->blks_per_lun * spp->luns_per_ch;
    spp->tt_blks = spp->blks_per_ch * spp->nchs;

    spp->pls_per_ch =  spp->pls_per_lun * spp->luns_per_ch;
    spp->tt_pls = spp->pls_per_ch * spp->nchs;

    spp->tt_luns = spp->luns_per_ch * spp->nchs;

    /* line is special, put it at the end */
    spp->blks_per_line = spp->tt_luns; /* TODO: to fix under multiplanes */
    spp->pgs_per_line = spp->blks_per_line * spp->pgs_per_blk;
    spp->secs_per_line = spp->pgs_per_line * spp->secs_per_pg;
    spp->tt_lines = spp->blks_per_lun; /* TODO: to fix under multiplanes */

    spp->gc_thres_pcent = n->bb_params.gc_thres_pcent/100.0;
    spp->gc_thres_lines = (int)((1 - spp->gc_thres_pcent) * spp->tt_lines);
    spp->gc_thres_pcent_high = n->bb_params.gc_thres_pcent_high/100.0;
    spp->gc_thres_lines_high = (int)((1 - spp->gc_thres_pcent_high) * spp->tt_lines);
    spp->enable_gc_delay = true;


    check_params(spp);
}

static void ssd_init_nand_page(struct nand_page *pg, struct ssdparams *spp)
{
    pg->nsecs = spp->secs_per_pg;
    pg->sec = g_malloc0(sizeof(nand_sec_status_t) * pg->nsecs);
    for (int i = 0; i < pg->nsecs; i++) {
        pg->sec[i] = SEC_FREE;
    }
    pg->status = PG_FREE;
}

static void ssd_init_nand_blk(struct nand_block *blk, struct ssdparams *spp)
{
    blk->npgs = spp->pgs_per_blk;
    blk->pg = g_malloc0(sizeof(struct nand_page) * blk->npgs);
    for (int i = 0; i < blk->npgs; i++) {
        ssd_init_nand_page(&blk->pg[i], spp);
    }
    blk->ipc = 0;
    blk->vpc = 0;
    blk->erase_cnt = 0;
    blk->wp = 0;
}

static void ssd_init_nand_plane(struct nand_plane *pl, struct ssdparams *spp)
{
    pl->nblks = spp->blks_per_pl;
    pl->blk = g_malloc0(sizeof(struct nand_block) * pl->nblks);
    for (int i = 0; i < pl->nblks; i++) {
        ssd_init_nand_blk(&pl->blk[i], spp);
    }
}

static void ssd_init_nand_lun(struct nand_lun *lun, struct ssdparams *spp)
{
    lun->npls = spp->pls_per_lun;
    lun->pl = g_malloc0(sizeof(struct nand_plane) * lun->npls);
    for (int i = 0; i < lun->npls; i++) {
        ssd_init_nand_plane(&lun->pl[i], spp);
    }
    lun->next_lun_avail_time = 0;
    lun->busy = false;
}

static void ssd_init_ch(struct ssd_channel *ch, struct ssdparams *spp)
{
    ch->nluns = spp->luns_per_ch;
    ch->lun = g_malloc0(sizeof(struct nand_lun) * ch->nluns);
    for (int i = 0; i < ch->nluns; i++) {
        ssd_init_nand_lun(&ch->lun[i], spp);
    }
    ch->next_ch_avail_time = 0;
    ch->busy = 0;
}

static void ssd_init_maptbl(struct ssd *ssd)
{
    struct ssdparams *spp = &ssd->sp;

    ssd->maptbl = g_malloc0(sizeof(struct ppa) * spp->tt_pgs);
    for (int i = 0; i < spp->tt_pgs; i++) {
        ssd->maptbl[i].ppa = UNMAPPED_PPA;
    }
}

static void ssd_init_rmap(struct ssd *ssd)
{
    struct ssdparams *spp = &ssd->sp;

    ssd->rmap = g_malloc0(sizeof(uint64_t) * spp->tt_pgs);
    for (int i = 0; i < spp->tt_pgs; i++) {
        ssd->rmap[i] = INVALID_LPN;
    }
}


/* Initialize CDFTL */
static void ssd_init_cdftl(struct ssd *ssd)
{
    struct cdftl *cd = &ssd->cdftl;
    struct ssdparams *spp = &ssd->sp;

    memset(cd, 0, sizeof(*cd));

    /* Initialize GTD */
    cd->gtd = g_malloc0(
        sizeof(struct cdftl_gtd_entry) * CDFTL_GTD_SIZE);

    for (int i = 0; i < CDFTL_GTD_SIZE; i++) {
        cd->gtd[i].tppn = CDFTL_INVALID_TPPN;
        cd->gtd[i].location = CDFTL_LOC_FLASH;
        cd->gtd[i].dirty = false;
    }

    /* Initialize CMT */
    QTAILQ_INIT(&cd->cmt_lru);
    cd->cmt_count = 0;

    for (int i = 0; i < CDFTL_CMT_BUCKETS; i++) {
        cd->cmt_hash[i] = NULL;
    }

    /* Initialize CTP */
    QTAILQ_INIT(&cd->ctp_lru);
    cd->ctp_count = 0;

    for (int i = 0; i < CDFTL_CTP_BUCKETS; i++) {
        cd->ctp_hash[i] = NULL;
    }

    /* Initialize shared cache capacity */
    cd->cache_used = 0;
    cd->cache_capacity = CDFTL_CACHE_UNITS;

    /* Initialize Translation Flash */
    for (int b = 0; b < CDFTL_MAP_BLOCKS; b++) {
        struct cdftl_map_block *blk = &cd->map_blocks[b];

        blk->pages = g_malloc0(
            sizeof(struct cdftl_map_page) * spp->pgs_per_blk);

        blk->wp = 0;
        blk->vpc = 0;
        blk->ipc = 0;
        blk->erase_cnt = 0;

        for (int p = 0; p < spp->pgs_per_blk; p++) {
            struct cdftl_map_page *pg = &blk->pages[p];

            pg->tvpn = INVALID_LPN;
            pg->status = PG_FREE;

            for (int e = 0; e < CDFTL_ENTRIES_PER_PAGE; e++) {
                pg->mappings[e].ppa = UNMAPPED_PPA;
            }
        }
    }

    /* Initialize translation write pointer */
    cd->map_write_block = 0;
    cd->map_free_blocks = CDFTL_MAP_BLOCKS - 1;

    /* Initialize translation flash timing */
    cd->map_next_avail_time = 0;

    /* Initialize statistics */
    memset(&cd->stats, 0, sizeof(cd->stats));

    printf("[CDFTL] Initialization complete\n");
    printf("[CDFTL] GTD entries: %d\n", CDFTL_GTD_SIZE);
    printf("[CDFTL] Cache capacity: %d units\n", cd->cache_capacity);
    printf("[CDFTL] Translation blocks: %d\n", CDFTL_MAP_BLOCKS);
}



void ssd_init(FemuCtrl *n)
{
    struct ssd *ssd = n->ssd;
    struct ssdparams *spp = &ssd->sp;

    ftl_assert(ssd);
    ssd->ctrl = n;

    ssd_init_params(spp, n);

    /* initialize ssd internal layout architecture */
    ssd->ch = g_malloc0(sizeof(struct ssd_channel) * spp->nchs);
    for (int i = 0; i < spp->nchs; i++) {
        ssd_init_ch(&ssd->ch[i], spp);
    }

    /* initialize maptbl */
    ssd_init_maptbl(ssd);

    /* initialize CDFTL */
    ssd_init_cdftl(ssd);

    /* initialize rmap */
    ssd_init_rmap(ssd);

    /* initialize all the lines */
    ssd_init_lines(ssd);

    /* initialize write pointer, this is how we allocate new pages for writes */
    ssd_init_write_pointer(ssd);

    qemu_thread_create(&ssd->ftl_thread, "FEMU-FTL-Thread", ftl_thread, n,
                       QEMU_THREAD_JOINABLE);
}

static inline bool valid_ppa(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    int ch = ppa->g.ch;
    int lun = ppa->g.lun;
    int pl = ppa->g.pl;
    int blk = ppa->g.blk;
    int pg = ppa->g.pg;
    int sec = ppa->g.sec;

    if (ch >= 0 && ch < spp->nchs && lun >= 0 && lun < spp->luns_per_ch && pl >=
        0 && pl < spp->pls_per_lun && blk >= 0 && blk < spp->blks_per_pl && pg
        >= 0 && pg < spp->pgs_per_blk && sec >= 0 && sec < spp->secs_per_pg)
        return true;

    return false;
}

static inline bool valid_lpn(struct ssd *ssd, uint64_t lpn)
{
    return (lpn < ssd->sp.tt_pgs);
}

static inline bool mapped_ppa(struct ppa *ppa)
{
    return !(ppa->ppa == UNMAPPED_PPA);
}

static inline struct ssd_channel *get_ch(struct ssd *ssd, struct ppa *ppa)
{
    return &(ssd->ch[ppa->g.ch]);
}

static inline struct nand_lun *get_lun(struct ssd *ssd, struct ppa *ppa)
{
    struct ssd_channel *ch = get_ch(ssd, ppa);
    return &(ch->lun[ppa->g.lun]);
}

static inline struct nand_plane *get_pl(struct ssd *ssd, struct ppa *ppa)
{
    struct nand_lun *lun = get_lun(ssd, ppa);
    return &(lun->pl[ppa->g.pl]);
}

static inline struct nand_block *get_blk(struct ssd *ssd, struct ppa *ppa)
{
    struct nand_plane *pl = get_pl(ssd, ppa);
    return &(pl->blk[ppa->g.blk]);
}

static inline struct line *get_line(struct ssd *ssd, struct ppa *ppa)
{
    return &(ssd->lm.lines[ppa->g.blk]);
}

static inline struct nand_page *get_pg(struct ssd *ssd, struct ppa *ppa)
{
    struct nand_block *blk = get_blk(ssd, ppa);
    return &(blk->pg[ppa->g.pg]);
}

static uint64_t ssd_advance_status(struct ssd *ssd, struct ppa *ppa, struct
        nand_cmd *ncmd)
{
    int c = ncmd->cmd;
    uint64_t cmd_stime = (ncmd->stime == 0) ? \
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : ncmd->stime;
    uint64_t nand_stime;
    struct ssdparams *spp = &ssd->sp;
    struct nand_lun *lun = get_lun(ssd, ppa);
    uint64_t lat = 0;

    switch (c) {
    case NAND_READ:
        /* read: perform NAND cmd first */
        nand_stime = (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                     lun->next_lun_avail_time;
        lun->next_lun_avail_time = nand_stime + spp->pg_rd_lat;
        lat = lun->next_lun_avail_time - cmd_stime;
#if 0
        lun->next_lun_avail_time = nand_stime + spp->pg_rd_lat;

        /* read: then data transfer through channel */
        chnl_stime = (ch->next_ch_avail_time < lun->next_lun_avail_time) ? \
            lun->next_lun_avail_time : ch->next_ch_avail_time;
        ch->next_ch_avail_time = chnl_stime + spp->ch_xfer_lat;

        lat = ch->next_ch_avail_time - cmd_stime;
#endif
        break;

    case NAND_WRITE:
        /* write: transfer data through channel first */
        nand_stime = (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                     lun->next_lun_avail_time;
        if (ncmd->type == USER_IO) {
            lun->next_lun_avail_time = nand_stime + spp->pg_wr_lat;
        } else {
            lun->next_lun_avail_time = nand_stime + spp->pg_wr_lat;
        }
        lat = lun->next_lun_avail_time - cmd_stime;

#if 0
        chnl_stime = (ch->next_ch_avail_time < cmd_stime) ? cmd_stime : \
                     ch->next_ch_avail_time;
        ch->next_ch_avail_time = chnl_stime + spp->ch_xfer_lat;

        /* write: then do NAND program */
        nand_stime = (lun->next_lun_avail_time < ch->next_ch_avail_time) ? \
            ch->next_ch_avail_time : lun->next_lun_avail_time;
        lun->next_lun_avail_time = nand_stime + spp->pg_wr_lat;

        lat = lun->next_lun_avail_time - cmd_stime;
#endif
        break;

    case NAND_ERASE:
        /* erase: only need to advance NAND status */
        nand_stime = (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                     lun->next_lun_avail_time;
        lun->next_lun_avail_time = nand_stime + spp->blk_er_lat;

        lat = lun->next_lun_avail_time - cmd_stime;
        break;

    default:
        ftl_err("Unsupported NAND command: 0x%x\n", c);
    }

    return lat;
}

/* update SSD status about one page from PG_VALID -> PG_INVALID */
static void mark_page_invalid(struct ssd *ssd, struct ppa *ppa)
{
    struct line_mgmt *lm = &ssd->lm;
    struct ssdparams *spp = &ssd->sp;
    struct nand_block *blk = NULL;
    struct nand_page *pg = NULL;
    bool was_full_line = false;
    struct line *line;

    /* update corresponding page status */
    pg = get_pg(ssd, ppa);
    ftl_assert(pg->status == PG_VALID);
    pg->status = PG_INVALID;

    /* update corresponding block status */
    blk = get_blk(ssd, ppa);
    ftl_assert(blk->ipc >= 0 && blk->ipc < spp->pgs_per_blk);
    blk->ipc++;
    ftl_assert(blk->vpc > 0 && blk->vpc <= spp->pgs_per_blk);
    blk->vpc--;

    /* update corresponding line status */
    line = get_line(ssd, ppa);
    ftl_assert(line->ipc >= 0 && line->ipc < spp->pgs_per_line);
    if (line->vpc == spp->pgs_per_line) {
        ftl_assert(line->ipc == 0);
        was_full_line = true;
    }
    line->ipc++;
    ftl_assert(line->vpc > 0 && line->vpc <= spp->pgs_per_line);
    /* Adjust the position of the victime line in the pq under over-writes */
    if (line->pos) {
        /* Note that line->vpc will be updated by this call */
        pqueue_change_priority(lm->victim_line_pq, line->vpc - 1, line);
    } else {
        line->vpc--;
    }

    if (was_full_line) {
        /* move line: "full" -> "victim" */
        QTAILQ_REMOVE(&lm->full_line_list, line, entry);
        lm->full_line_cnt--;
        pqueue_insert(lm->victim_line_pq, line);
        lm->victim_line_cnt++;
    }
}

static void mark_page_valid(struct ssd *ssd, struct ppa *ppa)
{
    struct nand_block *blk = NULL;
    struct nand_page *pg = NULL;
    struct line *line;

    /* update page status */
    pg = get_pg(ssd, ppa);
    ftl_assert(pg->status == PG_FREE);
    pg->status = PG_VALID;

    /* update corresponding block status */
    blk = get_blk(ssd, ppa);
    ftl_assert(blk->vpc >= 0 && blk->vpc < ssd->sp.pgs_per_blk);
    blk->vpc++;

    /* update corresponding line status */
    line = get_line(ssd, ppa);
    ftl_assert(line->vpc >= 0 && line->vpc < ssd->sp.pgs_per_line);
    line->vpc++;
}

static void mark_block_free(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    struct nand_block *blk = get_blk(ssd, ppa);
    struct nand_page *pg = NULL;

    for (int i = 0; i < spp->pgs_per_blk; i++) {
        /* reset page status */
        pg = &blk->pg[i];
        ftl_assert(pg->nsecs == spp->secs_per_pg);
        pg->status = PG_FREE;
    }

    /* reset block status */
    ftl_assert(blk->npgs == spp->pgs_per_blk);
    blk->ipc = 0;
    blk->vpc = 0;
    blk->erase_cnt++;
}

static void gc_read_page(struct ssd *ssd, struct ppa *ppa)
{
    /* advance ssd status, we don't care about how long it takes */
    if (ssd->sp.enable_gc_delay) {
        struct nand_cmd gcr;
        gcr.type = GC_IO;
        gcr.cmd = NAND_READ;
        gcr.stime = 0;
        ssd_advance_status(ssd, ppa, &gcr);
    }
}

/* move valid page data (already in DRAM) from victim line to a new page */
static uint64_t gc_write_page(struct ssd *ssd, struct ppa *old_ppa)
{
    struct ppa new_ppa;
    struct nand_lun *new_lun;
    uint64_t lpn = get_rmap_ent(ssd, old_ppa);

    ftl_assert(valid_lpn(ssd, lpn));
    new_ppa = get_new_page(ssd);
    /* Update CDFTL mapping during data GC */
    cdftl_gc_update(ssd, lpn, new_ppa);

    /* Update reference mapping */
    ssd->maptbl[lpn] = new_ppa;

    /* Update reverse mapping */
    set_rmap_ent(ssd, lpn, &new_ppa);
    set_rmap_ent(ssd, INVALID_LPN, old_ppa);

    /* Count data GC writes */
    ssd->cdftl.stats.gc_data_writes++;

    mark_page_valid(ssd, &new_ppa);
    /* need to advance the write pointer here */
    ssd_advance_write_pointer(ssd);

    qatomic_add(&ssd->ctrl->gc_write_bytes,
                (uint64_t)ssd->sp.secsz * ssd->sp.secs_per_pg);

    if (ssd->sp.enable_gc_delay) {
        struct nand_cmd gcw;
        gcw.type = GC_IO;
        gcw.cmd = NAND_WRITE;
        gcw.stime = 0;
        ssd_advance_status(ssd, &new_ppa, &gcw);
    }

    /* advance per-ch gc_endtime as well */
#if 0
    new_ch = get_ch(ssd, &new_ppa);
    new_ch->gc_endtime = new_ch->next_ch_avail_time;
#endif

    new_lun = get_lun(ssd, &new_ppa);
    new_lun->gc_endtime = new_lun->next_lun_avail_time;

    return 0;
}

static struct line *select_victim_line(struct ssd *ssd, bool force)
{
    struct line_mgmt *lm = &ssd->lm;
    struct line *victim_line = NULL;

    victim_line = pqueue_peek(lm->victim_line_pq);
    if (!victim_line) {
        return NULL;
    }

    if (!force && victim_line->ipc < ssd->sp.pgs_per_line / 8) {
        return NULL;
    }

    pqueue_pop(lm->victim_line_pq);
    victim_line->pos = 0;
    lm->victim_line_cnt--;

    /* victim_line is a danggling node now */
    return victim_line;
}

/* here ppa identifies the block we want to clean */
static void clean_one_block(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    struct nand_page *pg_iter = NULL;
    int cnt = 0;

    for (int pg = 0; pg < spp->pgs_per_blk; pg++) {
        ppa->g.pg = pg;
        pg_iter = get_pg(ssd, ppa);
        /* there shouldn't be any free page in victim blocks */
        ftl_assert(pg_iter->status != PG_FREE);
        if (pg_iter->status == PG_VALID) {
            gc_read_page(ssd, ppa);
            /* delay the maptbl update until "write" happens */
            gc_write_page(ssd, ppa);
            cnt++;
        }
    }

    ftl_assert(get_blk(ssd, ppa)->vpc == cnt);
}

static void mark_line_free(struct ssd *ssd, struct ppa *ppa)
{
    struct line_mgmt *lm = &ssd->lm;
    struct line *line = get_line(ssd, ppa);
    line->ipc = 0;
    line->vpc = 0;
    /* move this line to free line list */
    QTAILQ_INSERT_TAIL(&lm->free_line_list, line, entry);
    lm->free_line_cnt++;
}

static int do_gc(struct ssd *ssd, bool force)
{
    struct line *victim_line = NULL;
    struct ssdparams *spp = &ssd->sp;
    struct nand_lun *lunp;
    struct ppa ppa;
    int ch, lun;

    victim_line = select_victim_line(ssd, force);
    if (!victim_line) {
        return -1;
    }

    ppa.g.blk = victim_line->id;
    ftl_debug("GC-ing line:%d,ipc=%d,victim=%d,full=%d,free=%d\n", ppa.g.blk,
              victim_line->ipc, ssd->lm.victim_line_cnt, ssd->lm.full_line_cnt,
              ssd->lm.free_line_cnt);

    /* copy back valid data */
    for (ch = 0; ch < spp->nchs; ch++) {
        for (lun = 0; lun < spp->luns_per_ch; lun++) {
            ppa.g.ch = ch;
            ppa.g.lun = lun;
            ppa.g.pl = 0;
            lunp = get_lun(ssd, &ppa);
            clean_one_block(ssd, &ppa);
            mark_block_free(ssd, &ppa);

            if (spp->enable_gc_delay) {
                struct nand_cmd gce;
                gce.type = GC_IO;
                gce.cmd = NAND_ERASE;
                gce.stime = 0;
                ssd_advance_status(ssd, &ppa, &gce);
            }

            lunp->gc_endtime = lunp->next_lun_avail_time;
        }
    }

    /* update line status */
    mark_line_free(ssd, &ppa);

    return 0;
}

static uint64_t ssd_read(struct ssd *ssd, NvmeRequest *req)
{
    struct ssdparams *spp = &ssd->sp;
    uint64_t lba = req->slba;
    int nsecs = req->nlb;
    struct ppa ppa;
    uint64_t start_lpn = lba / spp->secs_per_pg;
    uint64_t end_lpn = (lba + nsecs - 1) / spp->secs_per_pg;
    uint64_t lpn;
    uint64_t sublat, maxlat = 0;

    if (end_lpn >= spp->tt_pgs) {
        ftl_err("start_lpn=%"PRIu64",tt_pgs=%d\n", start_lpn, ssd->sp.tt_pgs);
    }

    /* normal IO read path */
    for (lpn = start_lpn; lpn <= end_lpn; lpn++) {
        uint64_t prev_map_time = ssd->cdftl.map_next_avail_time;
        ppa = get_maptbl_ent(ssd, lpn);
        uint64_t ready_time =
            cdftl_mapping_ready_time(ssd, req->stime, prev_map_time);

        uint64_t map_lat = ready_time - req->stime;

        if (map_lat > maxlat) {
            maxlat = map_lat;
        }
        if (!mapped_ppa(&ppa) || !valid_ppa(ssd, &ppa)) {
            //printf("%s,lpn(%" PRId64 ") not mapped to valid ppa\n", ssd->ssdname, lpn);
            //printf("Invalid ppa,ch:%d,lun:%d,blk:%d,pl:%d,pg:%d,sec:%d\n",
            //ppa.g.ch, ppa.g.lun, ppa.g.blk, ppa.g.pl, ppa.g.pg, ppa.g.sec);
            continue;
        }

        struct nand_cmd srd;
        srd.type = USER_IO;
        srd.cmd = NAND_READ;
        srd.stime = ready_time;
        sublat = ssd_advance_status(ssd, &ppa, &srd);
        sublat += ready_time - req->stime;
        maxlat = (sublat > maxlat) ? sublat : maxlat;
    }

    return maxlat;
}

static uint64_t ssd_write(struct ssd *ssd, NvmeRequest *req)
{
    uint64_t lba = req->slba;
    struct ssdparams *spp = &ssd->sp;
    int len = req->nlb;
    uint64_t start_lpn = lba / spp->secs_per_pg;
    uint64_t end_lpn = (lba + len - 1) / spp->secs_per_pg;
    struct ppa ppa;
    uint64_t lpn;
    uint64_t curlat = 0, maxlat = 0;
    int r;

    if (end_lpn >= spp->tt_pgs) {
        ftl_err("start_lpn=%"PRIu64",tt_pgs=%d\n", start_lpn, ssd->sp.tt_pgs);
    }

    while (should_gc_high(ssd)) {
        /* perform GC here until !should_gc(ssd) */
        r = do_gc(ssd, true);
        if (r == -1)
            break;
    }

    for (lpn = start_lpn; lpn <= end_lpn; lpn++) {

        uint64_t prev_map_time = ssd->cdftl.map_next_avail_time;

        ppa = get_maptbl_ent(ssd, lpn);
        if (mapped_ppa(&ppa)) {
            /* update old page information first */
            mark_page_invalid(ssd, &ppa);
            set_rmap_ent(ssd, INVALID_LPN, &ppa);
        }

        /* new write */
        ppa = get_new_page(ssd);
        /* update maptbl */
        set_maptbl_ent(ssd, lpn, &ppa);
        /* update rmap */
        set_rmap_ent(ssd, lpn, &ppa);

        mark_page_valid(ssd, &ppa);
        ssd->cdftl.stats.host_data_writes++;

        /* need to advance the write pointer here */
        ssd_advance_write_pointer(ssd);

        struct nand_cmd swr;
        swr.type = USER_IO;
        swr.cmd = NAND_WRITE;

        uint64_t ready_time =
            cdftl_mapping_ready_time(
                ssd, req->stime, prev_map_time);

        swr.stime = ready_time;
        /* get latency statistics */
        curlat = ssd_advance_status(ssd, &ppa, &swr);

        curlat += ready_time - req->stime;
        maxlat = (curlat > maxlat) ? curlat : maxlat;
    }

    qatomic_add(&ssd->ctrl->host_write_bytes, req->data_bytes);
    return maxlat;
}

static uint64_t ssd_trim(struct ssd *ssd, NvmeRequest *req)
{
    struct ssdparams *spp = &ssd->sp;
    NvmeDsmRange *ranges = req->dsm_ranges;
    int nr_ranges = req->dsm_nr_ranges;
    // uint32_t attributes = req->dsm_attributes;
    
    int total_trimmed_pages = 0;
    int total_already_invalid = 0;
    int total_out_of_bounds = 0;
    
    if (!ranges || nr_ranges <= 0) {
        printf("TRIM: Invalid ranges or count\n");
        return 0;
    }
    
    // printf("TRIM: Processing %d ranges (attributes=0x%x)\n", nr_ranges, attributes);
    
    for (int range_idx = 0; range_idx < nr_ranges; range_idx++) {
        uint64_t slba = le64_to_cpu(ranges[range_idx].slba);
        uint32_t nlb = le32_to_cpu(ranges[range_idx].nlb);
        // uint32_t cattr = le32_to_cpu(ranges[range_idx].cattr);
        
        uint64_t start_lpn = slba / spp->secs_per_pg;
        uint64_t end_lpn = (slba + nlb - 1) / spp->secs_per_pg;
        uint64_t lpn;
        struct ppa ppa;
        int trimmed_pages = 0;
        int already_invalid = 0;

        // ftl_debug("TRIM Range %d: LBA %lu + %u sectors, LPN range %lu-%lu (%lu pages), cattr=0x%x\n", 
        //        range_idx, slba, nlb, start_lpn, end_lpn, end_lpn - start_lpn + 1, cattr);

        // Boundary check
        if (end_lpn >= spp->tt_pgs) {
            ftl_err("TRIM: Range %d exceeds FTL capacity - end_lpn=%lu, tt_pgs=%d\n", 
                   range_idx, end_lpn, spp->tt_pgs);
            total_out_of_bounds++;
            continue;  // Skip this range, continue with others
        }

        // Process each LPN in this range
        for (lpn = start_lpn; lpn <= end_lpn; lpn++) {
            ppa = get_maptbl_ent(ssd, lpn);
            
            // Skip already unmapped/invalid pages
            if (!mapped_ppa(&ppa) || !valid_ppa(ssd, &ppa)) {
                already_invalid++;
                continue;
            }

            // Invalidate the existing mapped page
            mark_page_invalid(ssd, &ppa);
            
            // Clear reverse mapping
            set_rmap_ent(ssd, INVALID_LPN, &ppa);
            
            // Set mapping table entry as unmapped
            ppa.ppa = UNMAPPED_PPA;
            set_maptbl_ent(ssd, lpn, &ppa);
            
            trimmed_pages++;
        }
        
        total_trimmed_pages += trimmed_pages;
        total_already_invalid += already_invalid;
        
        // ftl_debug("TRIM Range %d: %d pages trimmed, %d already invalid\n", 
        //        range_idx, trimmed_pages, already_invalid);
    }

    // ftl_debug("TRIM: Completed - %d pages trimmed, %d already invalid, %d out of bounds across %d ranges\n", 
    //        total_trimmed_pages, total_already_invalid, total_out_of_bounds, nr_ranges);

    // Free the ranges array
    g_free(ranges);
    req->dsm_ranges = NULL;
    req->dsm_nr_ranges = 0;
    req->dsm_attributes = 0;

    return 0;  // Assume TRIM operations have no NAND latency
}

static void *ftl_thread(void *arg)
{
    FemuCtrl *n = (FemuCtrl *)arg;
    struct ssd *ssd = n->ssd;
    NvmeRequest *req = NULL;
    uint64_t lat = 0;
    int rc;
    int i;
    uint64_t io_count = 0;
    #define CDFTL_STATS_INTERVAL 100000
    while (!*(ssd->dataplane_started_ptr)) {
        usleep(100000);
    }

    /* FIXME: not safe, to handle ->to_ftl and ->to_poller gracefully */
    ssd->to_ftl = n->to_ftl;
    ssd->to_poller = n->to_poller;

    while (1) {
        for (i = 1; i <= n->nr_pollers; i++) {
            if (!ssd->to_ftl[i] || !femu_ring_count(ssd->to_ftl[i]))
                continue;

            rc = femu_ring_dequeue(ssd->to_ftl[i], (void *)&req, 1);
            if (rc != 1) {
                printf("FEMU: FTL to_ftl dequeue failed\n");
            }

            ftl_assert(req);
            switch (req->cmd.opcode) {
            case NVME_CMD_WRITE:
                lat = ssd_write(ssd, req);
                break;
            case NVME_CMD_READ:
                lat = ssd_read(ssd, req);
                break;
            case NVME_CMD_DSM:
                if (req->dsm_ranges && req->dsm_nr_ranges > 0) {
                    lat = ssd_trim(ssd, req);
                }
                break;
            default:
                //ftl_err("FTL received unkown request type, ERROR\n");
                ;
            }

            req->reqlat = lat;
            req->expire_time += lat;

            rc = femu_ring_enqueue(ssd->to_poller[i], (void *)&req, 1);
            if (rc != 1) {
                ftl_err("FTL to_poller enqueue failed\n");
            }

            /* clean one line if needed (in the background) */
            if (should_gc(ssd)) {
                do_gc(ssd, false);
            }
            /* CDFTL periodic statistics */
            io_count++;

            if (io_count % CDFTL_STATS_INTERVAL == 0) {
            cdftl_print_stats(ssd);
            }
        }
    }

    return NULL;
}
