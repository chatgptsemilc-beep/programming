#ifndef __FEMU_FTL_H
#define __FEMU_FTL_H

#include "../nvme.h"

#define INVALID_PPA     (~(0ULL))
#define INVALID_LPN     (~(0ULL))
#define UNMAPPED_PPA    (~(0ULL))

/* CDFTL configuration */
#define CDFTL_CMT_SIZE          1024
#define CDFTL_CTP_SIZE          32
#define CDFTL_GTD_SIZE          3072

#define CDFTL_ENTRIES_PER_PAGE  512
#define CDFTL_MAP_BLOCKS        16
#define CDFTL_MAP_GC_THRESHOLD  1

#define CDFTL_CMT_BUCKETS       10
#define CDFTL_CTP_BUCKETS       5

#define CDFTL_LOC_CTP           0
#define CDFTL_LOC_FLASH         1

#define CDFTL_INVALID_TPPN      UINT64_MAX
#define CDFTL_CACHE_UNITS       \
    (CDFTL_CMT_SIZE + CDFTL_CTP_SIZE * CDFTL_ENTRIES_PER_PAGE)

enum {
    NAND_READ =  0,
    NAND_WRITE = 1,
    NAND_ERASE = 2,

    NAND_READ_LATENCY = 40000,
    NAND_PROG_LATENCY = 200000,
    NAND_ERASE_LATENCY = 2000000,
};

enum {
    USER_IO = 0,
    GC_IO = 1,
};

enum {
    SEC_FREE = 0,
    SEC_INVALID = 1,
    SEC_VALID = 2,

    PG_FREE = 0,
    PG_INVALID = 1,
    PG_VALID = 2
};

enum {
    FEMU_ENABLE_GC_DELAY = 1,
    FEMU_DISABLE_GC_DELAY = 2,

    FEMU_ENABLE_DELAY_EMU = 3,
    FEMU_DISABLE_DELAY_EMU = 4,

    FEMU_RESET_ACCT = 5,
    FEMU_ENABLE_LOG = 6,
    FEMU_DISABLE_LOG = 7,
};


#define BLK_BITS    (16)
#define PG_BITS     (16)
#define SEC_BITS    (8)
#define PL_BITS     (8)
#define LUN_BITS    (8)
#define CH_BITS     (7)

/* describe a physical page addr */
struct ppa {
    union {
        struct {
            uint64_t blk : BLK_BITS;
            uint64_t pg  : PG_BITS;
            uint64_t sec : SEC_BITS;
            uint64_t pl  : PL_BITS;
            uint64_t lun : LUN_BITS;
            uint64_t ch  : CH_BITS;
            uint64_t rsv : 1;
        } g;

        uint64_t ppa;
    };
};

typedef int nand_sec_status_t;

struct nand_page {
    nand_sec_status_t *sec;
    int nsecs;
    int status;
};

struct nand_block {
    struct nand_page *pg;
    int npgs;
    int ipc; /* invalid page count */
    int vpc; /* valid page count */
    int erase_cnt;
    int wp; /* current write pointer */
};

struct nand_plane {
    struct nand_block *blk;
    int nblks;
};

struct nand_lun {
    struct nand_plane *pl;
    int npls;
    uint64_t next_lun_avail_time;
    bool busy;
    uint64_t gc_endtime;
};

struct ssd_channel {
    struct nand_lun *lun;
    int nluns;
    uint64_t next_ch_avail_time;
    bool busy;
    uint64_t gc_endtime;
};

struct ssdparams {
    int secsz;        /* sector size in bytes */
    int secs_per_pg;  /* # of sectors per page */
    int pgs_per_blk;  /* # of NAND pages per block */
    int blks_per_pl;  /* # of blocks per plane */
    int pls_per_lun;  /* # of planes per LUN (Die) */
    int luns_per_ch;  /* # of LUNs per channel */
    int nchs;         /* # of channels in the SSD */

    int pg_rd_lat;    /* NAND page read latency in nanoseconds */
    int pg_wr_lat;    /* NAND page program latency in nanoseconds */
    int blk_er_lat;   /* NAND block erase latency in nanoseconds */
    int ch_xfer_lat;  /* channel transfer latency for one page in nanoseconds
                       * this defines the channel bandwith
                       */

    double gc_thres_pcent;
    int gc_thres_lines;
    double gc_thres_pcent_high;
    int gc_thres_lines_high;
    bool enable_gc_delay;

    /* below are all calculated values */
    int secs_per_blk; /* # of sectors per block */
    int secs_per_pl;  /* # of sectors per plane */
    int secs_per_lun; /* # of sectors per LUN */
    int secs_per_ch;  /* # of sectors per channel */
    int tt_secs;      /* # of sectors in the SSD */

    int pgs_per_pl;   /* # of pages per plane */
    int pgs_per_lun;  /* # of pages per LUN (Die) */
    int pgs_per_ch;   /* # of pages per channel */
    int tt_pgs;       /* total # of pages in the SSD */

    int blks_per_lun; /* # of blocks per LUN */
    int blks_per_ch;  /* # of blocks per channel */
    int tt_blks;      /* total # of blocks in the SSD */

    int secs_per_line;
    int pgs_per_line;
    int blks_per_line;
    int tt_lines;

    int pls_per_ch;   /* # of planes per channel */
    int tt_pls;       /* total # of planes in the SSD */

    int tt_luns;      /* total # of LUNs in the SSD */
};

typedef struct line {
    int id;  /* line id, the same as corresponding block id */
    int ipc; /* invalid page count in this line */
    int vpc; /* valid page count in this line */
    QTAILQ_ENTRY(line) entry; /* in either {free,victim,full} list */
    /* position in the priority queue for victim lines */
    size_t                  pos;
} line;

/* wp: record next write addr */
struct write_pointer {
    struct line *curline;
    int ch;
    int lun;
    int pg;
    int blk;
    int pl;
};

struct line_mgmt {
    struct line *lines;
    /* free line list, we only need to maintain a list of blk numbers */
    QTAILQ_HEAD(free_line_list, line) free_line_list;
    pqueue_t *victim_line_pq;
    //QTAILQ_HEAD(victim_line_list, line) victim_line_list;
    QTAILQ_HEAD(full_line_list, line) full_line_list;
    int tt_lines;
    int free_line_cnt;
    int victim_line_cnt;
    int full_line_cnt;
};

struct nand_cmd {
    int type;
    int cmd;
    int64_t stime; /* Coperd: request arrival time */
};


/* Global Translation Directory */
struct cdftl_gtd_entry {
    uint64_t tppn;
    bool location;
    bool dirty;
};

/* Cached Mapping Table */
struct cdftl_cmt_entry {
    uint64_t lpn;
    struct ppa ppa;
    bool dirty;

    struct cdftl_cmt_entry *hash_next;
    QTAILQ_ENTRY(cdftl_cmt_entry) lru_entry;
};

QTAILQ_HEAD(cdftl_cmt_lru, cdftl_cmt_entry);

/* Cached Translation Page */
struct cdftl_ctp_entry {
    uint64_t tvpn;
    struct ppa mappings[CDFTL_ENTRIES_PER_PAGE];

    struct cdftl_ctp_entry *hash_next;
    QTAILQ_ENTRY(cdftl_ctp_entry) lru_entry;
};

QTAILQ_HEAD(cdftl_ctp_lru, cdftl_ctp_entry);


/* Translation Flash Page */
struct cdftl_map_page {
    uint64_t tvpn;
    int status;
    struct ppa mappings[CDFTL_ENTRIES_PER_PAGE];
};

/* Translation Flash Block */
struct cdftl_map_block {
    struct cdftl_map_page *pages;

    int wp;
    int vpc;
    int ipc;
    int erase_cnt;
};

/* CDFTL Statistics */
struct cdftl_stats {
    uint64_t lookup_count;

    uint64_t cmt_hits;
    uint64_t ctp_hits;
    uint64_t cache_misses;

    uint64_t map_reads;
    uint64_t map_writes;
    uint64_t map_gc_reads;
    uint64_t map_gc_writes;
    uint64_t map_erases;

    uint64_t host_data_writes;
    uint64_t gc_data_writes;
};

/* CDFTL Management */
struct cdftl {
    struct cdftl_gtd_entry *gtd;

    /* CMT */
    struct cdftl_cmt_entry *cmt_hash[CDFTL_CMT_BUCKETS];
    union cdftl_cmt_lru cmt_lru;
    int cmt_count;

    /* CTP */
    struct cdftl_ctp_entry *ctp_hash[CDFTL_CTP_BUCKETS];
    union cdftl_ctp_lru ctp_lru;
    int ctp_count;

    /* Shared cache capacity */
    int cache_used;
    int cache_capacity;

    /* Translation Flash */
    struct cdftl_map_block map_blocks[CDFTL_MAP_BLOCKS];

    int map_write_block;
    int map_free_blocks;

    /* Translation Flash timing */
    uint64_t map_next_avail_time;

    /* Statistics */
    struct cdftl_stats stats;
};

struct ssd {
    char *ssdname;
    FemuCtrl *ctrl;
    struct ssdparams sp;
    struct ssd_channel *ch;
    struct ppa *maptbl; /* page level mapping table */
    uint64_t *rmap;     /* reverse mapptbl, assume it's stored in OOB */
    struct write_pointer wp;
    struct line_mgmt lm;
    /* CDFTL */
    struct cdftl cdftl;
    /* lockless ring for communication with NVMe IO thread */
    struct rte_ring **to_ftl;
    struct rte_ring **to_poller;
    bool *dataplane_started_ptr;
    QemuThread ftl_thread;
};

void ssd_init(FemuCtrl *n);

#ifdef FEMU_DEBUG_FTL
#define ftl_debug(fmt, ...) \
    do { printf("[FEMU] FTL-Dbg: " fmt, ## __VA_ARGS__); } while (0)
#else
#define ftl_debug(fmt, ...) \
    do { } while (0)
#endif

#define ftl_err(fmt, ...) \
    do { fprintf(stderr, "[FEMU] FTL-Err: " fmt, ## __VA_ARGS__); } while (0)

#define ftl_log(fmt, ...) \
    do { printf("[FEMU] FTL-Log: " fmt, ## __VA_ARGS__); } while (0)


/* FEMU assert() */
#ifdef FEMU_DEBUG_FTL
#define ftl_assert(expression) assert(expression)
#else
#define ftl_assert(expression)
#endif

#endif
