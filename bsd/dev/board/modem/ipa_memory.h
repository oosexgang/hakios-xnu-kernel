/*
 * What is where in the IPA's local memory: the agreement between its two processors, which the modem is told over QMI
 * (bsd/dev/board/modem/ipa_qmi.c), the memory is made ready by before that (bsd/dev/board/modem/mpss.c), and our tables and headers lie by
 * (bsd/dev/board/modem/ipa.c).
 *
 * It is IPA 4.11's, as Android's driver has it (ipa_4_11_mem_part) and Linux's (drivers/net/ipa/data/ipa_data-v4.11.c). Offsets are
 * in bytes from where the local memory begins inside the IPA's shared memory, which its register IPA_SHARED_MEM_SIZE says. Another
 * IPA has another layout.
 */
#ifndef DARWIN_IPA_MEMORY_H
#define DARWIN_IPA_MEMORY_H

/* the microcontroller's: its shared words, and from 0x80 its info. Left alone by this processor */
#define IPA_MEM_FIRST                   0x0288

/* the filter tables and the route tables, IPv4's and IPv6's, each once for the hashed rules and once for the others */
#define IPA_MEM_V4_FILTER_HASHED        0x0288
#define IPA_MEM_V4_FILTER               0x0308
#define IPA_MEM_V6_FILTER_HASHED        0x0388
#define IPA_MEM_V6_FILTER               0x0408
#define IPA_MEM_V4_ROUTE_HASHED         0x0488
#define IPA_MEM_V4_ROUTE                0x0508
#define IPA_MEM_V6_ROUTE_HASHED         0x0588
#define IPA_MEM_V6_ROUTE                0x0608
#define IPA_MEM_TABLE_SIZE              0x78    /* each: fifteen entries of eight bytes */

/* the headers put before packets: the modem's, and right behind them ours */
#define IPA_MEM_MODEM_HEADER            0x0688
#define IPA_MEM_MODEM_HEADER_SIZE       0x0240
#define IPA_MEM_HEADERS_SIZE            0x0440  /* both */

#define IPA_MEM_MODEM_PROC_CONTEXT      0x0ad0  /* the modem's processing contexts */
#define IPA_MEM_MODEM_PROC_CONTEXT_SIZE 0x0ac0
#define IPA_MEM_NAT                     0x17a0
#define IPA_MEM_MODEM_QUOTA_STATS       0x1d00  /* Android: stats_quota_q6 */
#define IPA_MEM_MODEM_QUOTA_STATS_SIZE  0x0030
#define IPA_MEM_DROP_STATS              0x27b0  /* Android: stats_drop */
#define IPA_MEM_DROP_STATS_SIZE         0x0020
#define IPA_MEM_MODEM                   0x27d8  /* the modem's own, for whatever it wants (Android: modem_ofst) */
#define IPA_MEM_MODEM_SIZE              0x0800
#define IPA_MEM_END                     0x3000

/* a word before a region that has one or two of them: written over, it says that the region before it was overrun */
#define IPA_MEM_CANARY                  0xdeadbeefu

_Static_assert(IPA_MEM_V6_ROUTE + IPA_MEM_TABLE_SIZE <= IPA_MEM_MODEM_HEADER - 8, "the tables end before the headers' canaries");
_Static_assert(IPA_MEM_MODEM_HEADER + IPA_MEM_HEADERS_SIZE <= IPA_MEM_MODEM_PROC_CONTEXT - 8, "... and the headers before the contexts'");
_Static_assert(IPA_MEM_MODEM_PROC_CONTEXT + IPA_MEM_MODEM_PROC_CONTEXT_SIZE <= IPA_MEM_NAT, "... and those before the NAT table");
_Static_assert(IPA_MEM_DROP_STATS + IPA_MEM_DROP_STATS_SIZE <= IPA_MEM_MODEM - 8, "... and the statistics before the modem's own");
_Static_assert(IPA_MEM_MODEM + IPA_MEM_MODEM_SIZE <= IPA_MEM_END, "... which ends inside the memory");

#endif /* DARWIN_IPA_MEMORY_H */
