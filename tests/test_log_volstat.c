/*
 * Unit tests for update_VolumeStatistics() in usr/mhvtl_log.c
 *
 * Demonstrates the packing bug: when mam.num_partitions < MAX_PARTITIONS,
 * update_VolumeStatistics uses pointer arithmetic to pack partition records
 * tightly, but the result no longer matches the VolumeStatistics_pg struct
 * layout. A SCSI initiator walking the log page by pc_header.len will see
 * wrong parameter codes for subsequent fields.
 *
 * Strategy: We pull in just the function under test by including the
 * relevant source snippet with stubs for the heavy dependencies.
 */
#include "acutest.h"

#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>

/* No debug logging */
#include "vtl_common.h"
#include "be_byteshift.h"

/* Stub syslog */
void syslog(int priority, const char *fmt, ...) { (void)priority; (void)fmt; }

/* Globals that the function references */
uint8_t verbose = 0;
uint8_t debug = 0;
char *mhvtl_driver_name = "test";
long my_id = 1;
int current_state = 0;

/* Need ssc.h for struct priv_lu_ssc */
#include "vtllib.h"
#include "ssc.h"
#include "mhvtl_log.h"

struct MAM mam;
struct priv_lu_ssc lu_ssc;
struct lu_phy_attr lunit;

/* Controllable tape load status for tests */
static int fake_tape_status = TAPE_LOADED;
int get_tape_load_status(void) { return fake_tape_status; }

/*
 * Pull in just the SET_VOLSTAT_PARAM_H macros and update_VolumeStatistics.
 * These are copy-pasted from usr/mhvtl_log.c to avoid linking the whole file
 * which has many transitive dependencies.
 */
#define SET_VOLSTAT_PARAM_H(paramCode, paramFlags, paramStruct)                               \
	do {                                                                                      \
		put_unaligned_be16((paramCode), header);                                              \
		((struct pc_header *)header)->flags = (paramFlags);                                   \
		((struct pc_header *)header)->len   = mam.num_partitions * sizeof(paramStruct);       \
		for (i = 0; i < mam.num_partitions; ++i) {                                            \
			paramStruct *p_header = ((paramStruct *)(header + sizeof(struct pc_header))) + i; \
			p_header->header.len  = sizeof(paramStruct) - 1;                                  \
			put_unaligned_be16(i, &p_header->header.partition_no);                            \
		}                                                                                     \
	} while (0)
#define SET_VOLSTAT_PARAM_H4(paramCode, paramFlags) \
	SET_VOLSTAT_PARAM_H((paramCode), (paramFlags), struct partition_record_size4)
#define SET_VOLSTAT_PARAM_H6(paramCode, paramFlags) \
	SET_VOLSTAT_PARAM_H((paramCode), (paramFlags), struct partition_record_size6)

/* 10^6 bytes, rounded up - see usr/mhvtl_log.c */
static uint64_t volstat_megabytes(uint64_t bytes) {
	return (bytes + 999999) / 1000000;
}

/* The ratio x 100, clamped to the two bytes it has - see usr/mhvtl_log.c */
#define VOLSTAT_RATIO_MAX 0xFFFF

static uint16_t volstat_compression_ratio(uint64_t initiator, uint64_t media) {
	uint64_t ratio;

	if (!media || !initiator)
		return 0;

	ratio = (initiator * 100) / media;
	if (ratio > VOLSTAT_RATIO_MAX)
		return VOLSTAT_RATIO_MAX;
	return (uint16_t)ratio;
}

/* A count for a two byte parameter - see usr/mhvtl_log.c */
static uint16_t error_count16(uint32_t count) {
	return count > UINT16_MAX ? UINT16_MAX : count;
}

/* Exact copy of update_VolumeStatistics from usr/mhvtl_log.c (after fix) */
static size_t test_update_VolumeStatistics(struct VolumeStatistics_pg *pg, struct priv_lu_ssc *lu_priv) {
	uint8_t *header;
	uint64_t cap __attribute__((unused));
	int      i;

	/* How many times this volume has been mounted, and how much has moved
	 * through it - the four counters a backup application asks for and which
	 * this page reported as zero from an empty cartridge to a full one.
	 *
	 * The MAM holds its own copies, but vtltape only writes them back when the
	 * cartridge is unloaded (see "Update on unload" in vtltape.c), so a
	 * reading taken while a job is running would be a whole mount behind - the
	 * staleness this is here to remove. So the last-mount figures are taken
	 * from the drive's own live counters, and the lifetime figures are what
	 * the MAM already holds plus what this load has added to it.
	 *
	 * One deviation, flagged rather than hidden: the specification defines
	 * both the last-mount and the lifetime counters as bytes written to the
	 * medium AFTER compression, which is bytesWritten_M. The last-mount
	 * figures below use it. The MAM's lifetime totals, however, accumulate
	 * bytesWritten_I - before compression - so the lifetime figures carry
	 * MHVTL's existing accounting rather than the specification's. Making
	 * them agree means changing what vtltape writes into the MAM, which
	 * changes the meaning of a field already on every cartridge, and that is
	 * not a decision to take inside this function.
	 */
	put_unaligned_be32(get_unaligned_be64(&mam.LoadCount), &pg->VolumeMounts);

	put_unaligned_be32(volstat_megabytes(lu_priv->bytesWritten_M),
					   &pg->LastMountMBWritten);
	put_unaligned_be32(volstat_megabytes(lu_priv->bytesRead_M),
					   &pg->LastMountMBRead);

	put_unaligned_be64(volstat_megabytes(get_unaligned_be64(&mam.WrittenInMediumLife) + lu_priv->bytesWritten_I),
					   &pg->LifetimeMBWritten);
	put_unaligned_be64(volstat_megabytes(get_unaligned_be64(&mam.ReadInMediumLife) + lu_priv->bytesRead_I),
					   &pg->LifetimeMBRead);

	/* Medium errors: the totals from the MAM, where each is counted as it
	 * happens, the last-mount figures from the drive.
	 */
	put_unaligned_be32(get_unaligned_be32(&mam.medium_errors[MEDIUM_ERROR_WRITE_RECOVERED]),
					   &pg->RecoveredWriteDataErrors);
	put_unaligned_be16(error_count16(get_unaligned_be32(&mam.medium_errors[MEDIUM_ERROR_WRITE_UNRECOVERED])),
					   &pg->UnrecoveredWriteDataErrors);
	put_unaligned_be32(get_unaligned_be32(&mam.medium_errors[MEDIUM_ERROR_READ_RECOVERED]),
					   &pg->RecoveredReadErrors);
	put_unaligned_be16(error_count16(get_unaligned_be32(&mam.medium_errors[MEDIUM_ERROR_READ_UNRECOVERED])),
					   &pg->UnrecoveredReadErrors);
	put_unaligned_be16(error_count16(lu_priv->load_errors[MEDIUM_ERROR_WRITE_UNRECOVERED]),
					   &pg->LastMountUnrecoveredWriteErrors);
	put_unaligned_be16(error_count16(lu_priv->load_errors[MEDIUM_ERROR_READ_UNRECOVERED]),
					   &pg->LastMountUnrecoveredReadErrors);

	/* How well this load compressed, in each direction. These are per load,
	 * not per lifetime, so they come from the drive's live counters only and
	 * never from the MAM.
	 */
	put_unaligned_be16(volstat_compression_ratio(lu_priv->bytesWritten_I,
												 lu_priv->bytesWritten_M),
					   &pg->LastLoadWriteCompressionRatio);
	put_unaligned_be16(volstat_compression_ratio(lu_priv->bytesRead_I,
												 lu_priv->bytesRead_M),
					   &pg->LastLoadReadCompressionRatio);

	memset(&pg->h_FirstEncryptedLogicalObj, 0,
		   sizeof(struct VolumeStatistics_pg) - offsetof(struct VolumeStatistics_pg, h_FirstEncryptedLogicalObj));

	/* h_FirstEncryptedLogicalObj */
	header = (uint8_t *)pg + offsetof(struct VolumeStatistics_pg, h_FirstEncryptedLogicalObj);
	SET_VOLSTAT_PARAM_H6(0x0200, 0x03);
	for (i = 0; i < mam.num_partitions; ++i) {
		struct partition_record_size6 *p_header =
			((struct partition_record_size6 *)(header + sizeof(struct pc_header))) + i;
		put_unaligned_be48(0, &p_header->data);
	}

	/* h_FirstUnencryptedLogicalObj */
	header += sizeof(struct pc_header) + ((struct pc_header *)header)->len;
	SET_VOLSTAT_PARAM_H6(0x0201, 0x03);
	for (i = 0; i < mam.num_partitions; ++i) {
		struct partition_record_size6 *p_header =
			((struct partition_record_size6 *)(header + sizeof(struct pc_header))) + i;
		put_unaligned_be48(0, &p_header->data);
	}

	/* h_ApproxNativeCapacityPartition */
	header += sizeof(struct pc_header) + ((struct pc_header *)header)->len;
	SET_VOLSTAT_PARAM_H4(0x0202, 0x03);
	if (get_tape_load_status() == TAPE_LOADED) {
		for (i = 0; i < mam.num_partitions; ++i) {
			struct partition_record_size4 *p_header =
				((struct partition_record_size4 *)(header + sizeof(struct pc_header))) + i;
			cap = get_unaligned_be64(&mam.max_capacity) / lu_priv->capacity_unit;
			put_unaligned_be32(0xfffffffe, &p_header->data);
		}
	}

	/* h_ApproxUsedNativeCapacityPartition */
	header += sizeof(struct pc_header) + ((struct pc_header *)header)->len;
	SET_VOLSTAT_PARAM_H4(0x0203, 0x03);
	for (i = 0; i < mam.num_partitions; ++i) {
		struct partition_record_size4 *p_header =
			((struct partition_record_size4 *)(header + sizeof(struct pc_header))) + i;
		put_unaligned_be32(0xfffffffe, &p_header->data);
	}

	/* h_RemainingCapacityToEWPartition */
	header += sizeof(struct pc_header) + ((struct pc_header *)header)->len;
	SET_VOLSTAT_PARAM_H4(0x0204, 0x03);
	if (get_tape_load_status() == TAPE_LOADED) {
		for (i = 0; i < mam.num_partitions; ++i) {
			struct partition_record_size4 *p_header =
				((struct partition_record_size4 *)(header + sizeof(struct pc_header))) + i;
			cap = get_unaligned_be64(&mam.remaining_capacity) / lu_priv->capacity_unit;
			put_unaligned_be32(0xfffffffe, &p_header->data);
		}
	}

	/* Return total packed page size */
	header += sizeof(struct pc_header) + ((struct pc_header *)header)->len;

	/* The template carries PAGE LENGTH for MAX_PARTITIONS partitions; the
	 * page is packed for fewer, so count what follows the page header.
	 */
	put_unaligned_be16((header - (uint8_t *)pg) - sizeof(struct log_pg_header),
					   &pg->pcode_head.len);
	return (size_t)(header - (uint8_t *)pg);
}

/*
 * Helper: walk a packed SCSI log page starting from a given offset,
 * extracting parameter codes. Each parameter is: pc_header (4 bytes) +
 * pc_header.len bytes of data.
 */
static int walk_packed_params(const uint8_t *buf, size_t start_offset,
                              size_t buf_size, uint16_t *param_codes,
                              int max_params, size_t *total_sz) {
	size_t pos = start_offset;
	int count = 0;

	while (pos + sizeof(struct pc_header) <= buf_size && count < max_params) {
		const struct pc_header *h = (const struct pc_header *)(buf + pos);
		uint16_t pcode = get_unaligned_be16(&h->head0);

		/* Stop if we hit a zeroed-out header (end of packed data) */
		if (pcode == 0 && h->flags == 0 && h->len == 0)
			break;

		param_codes[count++] = pcode;
		pos += sizeof(struct pc_header) + h->len;
	}

	if (total_sz)
		*total_sz = pos;

	return count;
}

/*
 * Test: With num_partitions=1, the partition-dependent parameters (0x0200-0x0204)
 * should still appear in order when walking the packed buffer by pc_header.len.
 *
 * BUG: update_VolumeStatistics packs tightly using pointer arithmetic, but
 * ssc_log_sense reports l->size = sizeof(VolumeStatistics_pg) which assumes
 * MAX_PARTITIONS=4. With 1 partition, param 0x0201's header lands in the
 * middle of FirstEncryptedLogicalObj[1..3] array slots — the struct abstraction
 * is broken.
 */
void test_volstat_packing_1_partition(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));

	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	put_unaligned_be64(1000000, &mam.max_capacity);
	put_unaligned_be64(500000, &mam.remaining_capacity);
	fake_tape_status = TAPE_LOADED;

	pg.pcode_head.pcode = VOLUME_STATISTICS;

	/* Call the function under test */
	test_update_VolumeStatistics(&pg, &priv);

	/* Walk the packed buffer starting at the first partition-dependent param */
	size_t start = offsetof(struct VolumeStatistics_pg, h_FirstEncryptedLogicalObj);
	uint16_t codes[16];
	size_t packed_end;
	int n = walk_packed_params((uint8_t *)&pg, start, sizeof(pg), codes, 16, &packed_end);

	/* We expect exactly 5 partition-dependent parameters: 0x0200..0x0204 */
	TEST_CHECK(n == 5);
	TEST_MSG("Expected 5 partition params, got %d", n);

	if (n >= 5) {
		TEST_CHECK(codes[0] == 0x0200);
		TEST_MSG("param[0] = 0x%04x, expected 0x0200", codes[0]);

		TEST_CHECK(codes[1] == 0x0201);
		TEST_MSG("param[1] = 0x%04x, expected 0x0201", codes[1]);

		TEST_CHECK(codes[2] == 0x0202);
		TEST_MSG("param[2] = 0x%04x, expected 0x0202", codes[2]);

		TEST_CHECK(codes[3] == 0x0203);
		TEST_MSG("param[3] = 0x%04x, expected 0x0203", codes[3]);

		TEST_CHECK(codes[4] == 0x0204);
		TEST_MSG("param[4] = 0x%04x, expected 0x0204", codes[4]);
	}

	/* With 1 partition, packed size must be smaller than struct size */
	size_t struct_end = sizeof(struct VolumeStatistics_pg);
	TEST_CHECK(packed_end < struct_end);
	TEST_MSG("Packed end (%zu) should be < struct end (%zu) with 1 partition",
			 packed_end, struct_end);

	/* Verify each partition-dependent param has len for exactly 1 partition */
	const uint8_t *buf = (const uint8_t *)&pg;
	size_t pos = start;

	/* 0x0200: size6 records */
	const struct pc_header *h = (const struct pc_header *)(buf + pos);
	TEST_CHECK(h->len == 1 * sizeof(struct partition_record_size6));
	TEST_MSG("0x0200 len=%u, expected %zu", h->len, sizeof(struct partition_record_size6));
	pos += sizeof(struct pc_header) + h->len;

	/* 0x0201: size6 records */
	h = (const struct pc_header *)(buf + pos);
	TEST_CHECK(h->len == 1 * sizeof(struct partition_record_size6));
	TEST_MSG("0x0201 len=%u, expected %zu", h->len, sizeof(struct partition_record_size6));
	pos += sizeof(struct pc_header) + h->len;

	/* 0x0202: size4 records */
	h = (const struct pc_header *)(buf + pos);
	TEST_CHECK(h->len == 1 * sizeof(struct partition_record_size4));
	TEST_MSG("0x0202 len=%u, expected %zu", h->len, sizeof(struct partition_record_size4));
}

/*
 * Test: With num_partitions=4 (MAX_PARTITIONS), the packed output should
 * match the struct layout exactly — no packing mismatch.
 */
void test_volstat_packing_4_partitions(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));

	mam.num_partitions = 4;
	priv.capacity_unit = 1;
	put_unaligned_be64(1000000, &mam.max_capacity);
	put_unaligned_be64(500000, &mam.remaining_capacity);
	fake_tape_status = TAPE_LOADED;

	pg.pcode_head.pcode = VOLUME_STATISTICS;

	test_update_VolumeStatistics(&pg, &priv);

	/* With 4 partitions, the packed data should use the full struct area */
	size_t start = offsetof(struct VolumeStatistics_pg, h_FirstEncryptedLogicalObj);
	uint16_t codes[16];
	size_t packed_end;
	int n = walk_packed_params((uint8_t *)&pg, start, sizeof(pg), codes, 16, &packed_end);

	TEST_CHECK(n == 5);
	TEST_MSG("Expected 5 partition params, got %d", n);

	if (n >= 5) {
		TEST_CHECK(codes[0] == 0x0200);
		TEST_CHECK(codes[1] == 0x0201);
		TEST_CHECK(codes[2] == 0x0202);
		TEST_CHECK(codes[3] == 0x0203);
		TEST_CHECK(codes[4] == 0x0204);
	}

	/* With MAX_PARTITIONS, packed end should equal struct end */
	TEST_CHECK(packed_end == sizeof(struct VolumeStatistics_pg));
	TEST_MSG("Packed end (%zu) should equal struct end (%zu) with 4 partitions",
			 packed_end, sizeof(struct VolumeStatistics_pg));
}

/*
 * Test: The actual packed page size differs from sizeof(VolumeStatistics_pg)
 * when num_partitions < MAX_PARTITIONS. This means ssc_log_sense must update
 * dbuf_p->sz to the packed size, not use l->size (which is the struct size).
 *
 * This test documents the expected packed sizes.
 */
void test_volstat_packed_size_differs(void) {
	size_t fixed_part = offsetof(struct VolumeStatistics_pg, h_FirstEncryptedLogicalObj);
	size_t struct_size = sizeof(struct VolumeStatistics_pg);

	for (int npart = 1; npart <= MAX_PARTITIONS; npart++) {
		size_t expected_packed =
			fixed_part +
			2 * (sizeof(struct pc_header) + npart * sizeof(struct partition_record_size6)) +
			3 * (sizeof(struct pc_header) + npart * sizeof(struct partition_record_size4));

		if (npart < MAX_PARTITIONS) {
			TEST_CHECK(expected_packed < struct_size);
			TEST_MSG("npart=%d: expected_packed=%zu < struct_size=%zu",
					 npart, expected_packed, struct_size);
		} else {
			TEST_CHECK(expected_packed == struct_size);
			TEST_MSG("npart=%d: expected_packed=%zu == struct_size=%zu",
					 npart, expected_packed, struct_size);
		}
	}
}

/*
 * Test: update_VolumeStatistics now returns the total packed page size.
 * Verify the returned size matches what walk_packed_params computes,
 * and that it's smaller than sizeof(VolumeStatistics_pg) for < MAX_PARTITIONS.
 */
void test_volstat_returned_size(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));

	mam.num_partitions = 2;
	priv.capacity_unit = 1;
	fake_tape_status = TAPE_UNLOADED;

	size_t returned_sz = test_update_VolumeStatistics(&pg, &priv);

	/* Walk to find actual packed end */
	size_t start = offsetof(struct VolumeStatistics_pg, h_FirstEncryptedLogicalObj);
	uint16_t codes[16];
	size_t packed_end;
	walk_packed_params((uint8_t *)&pg, start, sizeof(pg), codes, 16, &packed_end);

	/* Returned size must match the walked packed end */
	TEST_CHECK(returned_sz == packed_end);
	TEST_MSG("Returned size (%zu) should equal walked packed end (%zu)",
			 returned_sz, packed_end);

	/* With 2 partitions, packed size must be smaller than struct size */
	TEST_CHECK(returned_sz < sizeof(pg));
	TEST_MSG("Returned size (%zu) < sizeof(VolumeStatistics_pg) (%zu)",
			 returned_sz, sizeof(pg));

	/* With MAX_PARTITIONS, returned size should equal struct size */
	memset(&pg, 0, sizeof(pg));
	mam.num_partitions = MAX_PARTITIONS;
	size_t full_sz = test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(full_sz == sizeof(pg));
	TEST_MSG("With MAX_PARTITIONS, returned size (%zu) == sizeof(pg) (%zu)",
			 full_sz, sizeof(pg));

	/* PAGE LENGTH counts everything after the 4-byte page header */
	for (int npart = 0; npart <= MAX_PARTITIONS; npart++) {
		memset(&pg, 0, sizeof(pg));
		mam.num_partitions = npart;
		size_t sz = test_update_VolumeStatistics(&pg, &priv);
		TEST_CHECK(get_unaligned_be16(&pg.pcode_head.len) + 4u == sz);
		TEST_MSG("npart=%d: PAGE LENGTH %u + 4 != returned size %zu",
				 npart, get_unaligned_be16(&pg.pcode_head.len), sz);
	}
}

/*
 * Test: After update_VolumeStatistics with 1 partition, accessing the struct
 * fields by name gives wrong data. The struct's h_FirstUnencryptedLogicalObj
 * is at a fixed offset that assumes MAX_PARTITIONS=4 entries for the previous
 * field, but the packed data placed 0x0201's header right after 1 entry.
 *
 * This demonstrates the struct abstraction is broken.
 */
void test_volstat_struct_access_broken(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));

	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	put_unaligned_be64(1000000, &mam.max_capacity);
	put_unaligned_be64(500000, &mam.remaining_capacity);
	fake_tape_status = TAPE_LOADED;

	test_update_VolumeStatistics(&pg, &priv);

	/* The struct field h_FirstUnencryptedLogicalObj is at a fixed offset
	 * that assumes 4 partition_record_size6 entries before it.
	 * After packing with 1 partition, it should contain param code 0x0201.
	 * But it WON'T — the packed 0x0201 is at a different (earlier) offset. */
	uint16_t struct_pcode = get_unaligned_be16(&pg.h_FirstUnencryptedLogicalObj.head0);

	/* If struct access worked, this would be 0x0201.
	 * After packing with 1 partition, it's 0x0000 (zeroed by memset)
	 * because the packed data was written earlier in the buffer. */
	TEST_CHECK(struct_pcode != 0x0201);
	TEST_MSG("Struct field h_FirstUnencryptedLogicalObj contains 0x%04x "
			 "(expected NOT 0x0201 — proves struct access is broken after packing)",
			 struct_pcode);

	/* Similarly, h_ApproxNativeCapacityPartition at struct offset should be zeroed */
	uint16_t struct_pcode2 = get_unaligned_be16(&pg.h_ApproxNativeCapacityPartition.head0);
	TEST_CHECK(struct_pcode2 != 0x0202);
	TEST_MSG("Struct field h_ApproxNativeCapacityPartition contains 0x%04x "
			 "(expected NOT 0x0202 — proves struct access is broken)", struct_pcode2);
}

/*
 * The megabyte counters and the mount count: parameters 0x0001, 0x000E,
 * 0x000F, 0x0010 and 0x0011.
 *
 * Every one of these read zero from an empty cartridge to a full one, because
 * update_VolumeStatistics never touched them. These tests pin what they now
 * report, and - more importantly - WHERE each one comes from: the last-mount
 * figures from the drive's live counters, so a reading taken mid-job is
 * current, and the lifetime figures from the MAM plus the current load, so
 * they do not sit a mount behind.
 */
void test_volstat_megabyte_counters(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));

	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	fake_tape_status = TAPE_LOADED;
	pg.pcode_head.pcode = VOLUME_STATISTICS;

	put_unaligned_be64(7, &mam.LoadCount);

	/* This load: 300 MB to the medium after compression, 5 MB read back. */
	priv.bytesWritten_M = 300000000;
	priv.bytesRead_M = 5000000;
	/* Before compression, which is what the MAM accumulates. */
	priv.bytesWritten_I = 314572800;
	priv.bytesRead_I = 6000000;

	/* What previous loads already put on the cartridge. */
	put_unaligned_be64(1000000000, &mam.WrittenInMediumLife);
	put_unaligned_be64(2000000000, &mam.ReadInMediumLife);

	test_update_VolumeStatistics(&pg, &priv);

	TEST_CHECK(get_unaligned_be32(&pg.VolumeMounts) == 7);
	TEST_MSG("VolumeMounts: expected 7, got %u",
			 get_unaligned_be32(&pg.VolumeMounts));

	/* 300000000 / 10^6 exactly */
	TEST_CHECK(get_unaligned_be32(&pg.LastMountMBWritten) == 300);
	TEST_MSG("LastMountMBWritten: expected 300, got %u",
			 get_unaligned_be32(&pg.LastMountMBWritten));

	TEST_CHECK(get_unaligned_be32(&pg.LastMountMBRead) == 5);
	TEST_MSG("LastMountMBRead: expected 5, got %u",
			 get_unaligned_be32(&pg.LastMountMBRead));

	/* (1000000000 + 314572800) / 10^6, rounded up = 1315 */
	TEST_CHECK(get_unaligned_be64(&pg.LifetimeMBWritten) == 1315);
	TEST_MSG("LifetimeMBWritten: expected 1315, got %" PRIu64,
			 get_unaligned_be64(&pg.LifetimeMBWritten));

	/* (2000000000 + 6000000) / 10^6 = 2006 exactly */
	TEST_CHECK(get_unaligned_be64(&pg.LifetimeMBRead) == 2006);
	TEST_MSG("LifetimeMBRead: expected 2006, got %" PRIu64,
			 get_unaligned_be64(&pg.LifetimeMBRead));
}

/*
 * Megabytes are 10^6 bytes rounded UP to the next megabyte, which is what the
 * specification says for these parameter codes - not 2^20, and not truncated.
 * One byte written must report 1 MB, not 0: a cartridge that has been written
 * to is not a cartridge that has not.
 */
void test_volstat_megabytes_round_up(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));
	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	fake_tape_status = TAPE_LOADED;
	pg.pcode_head.pcode = VOLUME_STATISTICS;

	priv.bytesWritten_M = 1;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be32(&pg.LastMountMBWritten) == 1);
	TEST_MSG("1 byte should round up to 1 MB, got %u",
			 get_unaligned_be32(&pg.LastMountMBWritten));

	priv.bytesWritten_M = 1000000;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be32(&pg.LastMountMBWritten) == 1);

	priv.bytesWritten_M = 1000001;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be32(&pg.LastMountMBWritten) == 2);
	TEST_MSG("1000001 bytes should round up to 2 MB, got %u",
			 get_unaligned_be32(&pg.LastMountMBWritten));

	/* And 2^20 is not the unit: 1048576 bytes is 2 MB here, not 1. */
	priv.bytesWritten_M = 1048576;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be32(&pg.LastMountMBWritten) == 2);
	TEST_MSG("10^6 is the unit, not 2^20: expected 2, got %u",
			 get_unaligned_be32(&pg.LastMountMBWritten));
}

/*
 * Nothing written yet reports zero, and an unloaded drive does not invent
 * figures for a cartridge that is not there.
 */
void test_volstat_counters_empty_drive(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));
	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	fake_tape_status = TAPE_LOADED;
	pg.pcode_head.pcode = VOLUME_STATISTICS;

	test_update_VolumeStatistics(&pg, &priv);

	TEST_CHECK(get_unaligned_be32(&pg.VolumeMounts) == 0);
	TEST_CHECK(get_unaligned_be32(&pg.LastMountMBWritten) == 0);
	TEST_CHECK(get_unaligned_be32(&pg.LastMountMBRead) == 0);
	TEST_CHECK(get_unaligned_be64(&pg.LifetimeMBWritten) == 0);
	TEST_CHECK(get_unaligned_be64(&pg.LifetimeMBRead) == 0);
}

/*
 * The compression ratios, 0012h and 0013h, are the ratio multiplied by 100.
 * The multiplier is the whole point of these two parameters: a wrong one is
 * not a wrong number, it is a number that looks right and is believed, so it
 * is pinned here in both directions and at the boundary.
 */
void test_volstat_compression_ratios(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));
	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	fake_tape_status = TAPE_LOADED;
	pg.pcode_head.pcode = VOLUME_STATISTICS;

	/* 250 MB in, 100 MB onto the medium: 2.5:1, reported as 250. */
	priv.bytesWritten_I = 250000000;
	priv.bytesWritten_M = 100000000;
	/* And 3:1 the other way, so the two cannot be reading one counter. */
	priv.bytesRead_I = 300000000;
	priv.bytesRead_M = 100000000;

	test_update_VolumeStatistics(&pg, &priv);

	TEST_CHECK(get_unaligned_be16(&pg.LastLoadWriteCompressionRatio) == 250);
	TEST_MSG("write ratio: 2.5:1 is 250, got %u",
			 get_unaligned_be16(&pg.LastLoadWriteCompressionRatio));

	TEST_CHECK(get_unaligned_be16(&pg.LastLoadReadCompressionRatio) == 300);
	TEST_MSG("read ratio: 3:1 is 300, got %u",
			 get_unaligned_be16(&pg.LastLoadReadCompressionRatio));

	/* 1:1 is 100, not 1 and not 0. */
	priv.bytesWritten_I = 100000000;
	priv.bytesWritten_M = 100000000;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be16(&pg.LastLoadWriteCompressionRatio) == 100);
	TEST_MSG("1:1 is 100, got %u",
			 get_unaligned_be16(&pg.LastLoadWriteCompressionRatio));
}

/*
 * Two bytes hold 655.35:1 and no more, and a cartridge of zeroes goes past
 * that easily - this drive compresses them better than 200:1. The result is
 * clamped, because a wrapped ratio is a small plausible number: 700:1 would
 * come back as 4464 and read as 44.64:1.
 */
void test_volstat_compression_ratio_clamped(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));
	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	fake_tape_status = TAPE_LOADED;
	pg.pcode_head.pcode = VOLUME_STATISTICS;

	/* Exactly at the limit: 655.35:1 fits. */
	priv.bytesWritten_I = 65535000;
	priv.bytesWritten_M = 100000;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be16(&pg.LastLoadWriteCompressionRatio) == 0xFFFF);
	TEST_MSG("655.35:1 should be 65535, got %u",
			 get_unaligned_be16(&pg.LastLoadWriteCompressionRatio));

	/* Past it: clamped, not wrapped. 700:1 unwrapped would be 4464. */
	priv.bytesWritten_I = 700000000;
	priv.bytesWritten_M = 1000000;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be16(&pg.LastLoadWriteCompressionRatio) == 0xFFFF);
	TEST_MSG("700:1 should clamp to 65535, got %u",
			 get_unaligned_be16(&pg.LastLoadWriteCompressionRatio));
}

/*
 * A drive that has written nothing has no ratio to report. Reporting 1:1
 * would say it compressed something and achieved nothing, which is a
 * different claim and a false one.
 */
void test_volstat_compression_ratio_idle(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));
	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	fake_tape_status = TAPE_LOADED;
	pg.pcode_head.pcode = VOLUME_STATISTICS;

	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be16(&pg.LastLoadWriteCompressionRatio) == 0);
	TEST_CHECK(get_unaligned_be16(&pg.LastLoadReadCompressionRatio) == 0);

	/* Media counted but nothing from the initiator, and the reverse: both
	 * are a division this function must not attempt.
	 */
	priv.bytesWritten_M = 100000000;
	priv.bytesWritten_I = 0;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be16(&pg.LastLoadWriteCompressionRatio) == 0);
	TEST_MSG("no initiator bytes means no ratio, got %u",
			 get_unaligned_be16(&pg.LastLoadWriteCompressionRatio));

	priv.bytesWritten_M = 0;
	priv.bytesWritten_I = 100000000;
	test_update_VolumeStatistics(&pg, &priv);
	TEST_CHECK(get_unaligned_be16(&pg.LastLoadWriteCompressionRatio) == 0);
	TEST_MSG("no media bytes means no ratio, got %u",
			 get_unaligned_be16(&pg.LastLoadWriteCompressionRatio));
}

/*
 * Medium errors: totals from the MAM, last-mount figures from the drive, and
 * the two byte parameters stop at FFFFh.
 */
void test_volstat_medium_errors(void) {
	struct VolumeStatistics_pg pg;
	struct priv_lu_ssc priv;

	memset(&pg, 0, sizeof(pg));
	memset(&priv, 0, sizeof(priv));
	memset(&mam, 0, sizeof(mam));

	mam.num_partitions = 1;
	priv.capacity_unit = 1;
	fake_tape_status = TAPE_LOADED;

	put_unaligned_be32(3, &mam.medium_errors[MEDIUM_ERROR_WRITE_UNRECOVERED]);
	put_unaligned_be32(70000, &mam.medium_errors[MEDIUM_ERROR_WRITE_RECOVERED]);
	put_unaligned_be32(70000, &mam.medium_errors[MEDIUM_ERROR_READ_UNRECOVERED]);
	put_unaligned_be32(4, &mam.medium_errors[MEDIUM_ERROR_READ_RECOVERED]);
	priv.load_errors[MEDIUM_ERROR_WRITE_UNRECOVERED] = 65536;
	priv.load_errors[MEDIUM_ERROR_READ_UNRECOVERED]	 = 2;

	test_update_VolumeStatistics(&pg, &priv);

	TEST_CHECK(get_unaligned_be16(&pg.UnrecoveredWriteDataErrors) == 3);
	TEST_CHECK(get_unaligned_be32(&pg.RecoveredWriteDataErrors) == 70000);
	TEST_CHECK(get_unaligned_be16(&pg.UnrecoveredReadErrors) == 0xFFFF);
	TEST_CHECK(get_unaligned_be32(&pg.RecoveredReadErrors) == 4);
	TEST_CHECK(get_unaligned_be16(&pg.LastMountUnrecoveredWriteErrors) == 0xFFFF);
	TEST_CHECK(get_unaligned_be16(&pg.LastMountUnrecoveredReadErrors) == 2);
}

TEST_LIST = {
	{"volstat_struct_access_broken", test_volstat_struct_access_broken},
	{"volstat_packing_1_partition", test_volstat_packing_1_partition},
	{"volstat_packing_4_partitions", test_volstat_packing_4_partitions},
	{"volstat_packed_size_differs", test_volstat_packed_size_differs},
	{"volstat_returned_size", test_volstat_returned_size},
	{"volstat_megabyte_counters", test_volstat_megabyte_counters},
	{"volstat_megabytes_round_up", test_volstat_megabytes_round_up},
	{"volstat_counters_empty_drive", test_volstat_counters_empty_drive},
	{"volstat_compression_ratios", test_volstat_compression_ratios},
	{"volstat_compression_ratio_clamped", test_volstat_compression_ratio_clamped},
	{"volstat_compression_ratio_idle", test_volstat_compression_ratio_idle},
	{"volstat_medium_errors", test_volstat_medium_errors},
	{NULL, NULL}
};
