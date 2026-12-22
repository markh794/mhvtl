/*
 * This handles any SCSI OP 'mode sense / mode select'
 *
 * Copyright (C) 2005 - 2025 Mark Harvey markh794 at gmail dot com
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 *
 * See comments in vtltape.c for a more complete version release...
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include "mhvtl_list.h"
#include "logging.h"
#include "vtllib.h"
#include "ssc.h"
#include "be_byteshift.h"
#include "mhvtl_log.h"

#define LOG_PG_HEADER(pageCode) \
	{(uint8_t)(pageCode), 0x00, 0x00}
#define LOG_PARAM(paramCode, flags, name) \
	{                                     \
		(uint8_t)((paramCode) >> 8),      \
		(uint8_t)((paramCode) & 0xFF),    \
		(flags),                          \
		sizeof(pg->name),                 \
	},                                    \
		.name

const char *log_page_desc[LOG_PAGE_DESC_SZ] = {
	[0x00 ... 0x37]				  = "Unsupported Log page",
	[SUPPORTED_LOG_PAGES]		  = "Supported Log pages",
	[BUFFER_UNDER_OVER_RUN]		  = "Buffer Under/Over Run",
	[WRITE_ERROR_COUNTER]		  = "Write Error Counter",
	[READ_ERROR_COUNTER]		  = "Read Error Counter",
	[READ_REVERSE_ERROR_COUNTER]  = "Read Reverse Error Counter",
	[VERIFY_ERROR_COUNTER]		  = "Verify Error Counter",
	[NON_MEDIUM_ERROR_COUNTER]	  = "Non-Medium Error Counter",
	[LAST_n_ERROR]				  = "Last N Error",
	[FORMAT_STATUS]				  = "Format Status",
	[LAST_n_DEFERRED_ERROR]		  = "Last N Deferred Error",
	[SEQUENTIAL_ACCESS_DEVICE]	  = "Sequential Access Device",
	[TEMPERATURE_PAGE]			  = "Temperature Page",
	[START_STOP_CYCLE_COUNTER]	  = "Start/Stop Cycle Counter",
	[APPLICATION_CLIENT]		  = "Application Client",
	[SELFTEST_RESULTS]			  = "Selftest Results",
	[VOLUME_STATISTICS]			  = "Volume Statistics",
	[DEVICE_STATUS]				  = "VHF Device Status",
	[DEVICE_STATISTICS]			  = "Device Statistics",
	[TAPE_ALERT]				  = "Tape Alert",
	[INFORMATIONAL_EXCEPTIONS]	  = "Informational Exceptions",
	[TAPE_USAGE]				  = "Tape Usage",
	[TAPE_CAPACITY]				  = "Tape Capacity",
	[DATA_COMPRESSION]			  = "Data Compression",
	[PERFORMANCE_CHARACTERISTICS] = "Performance Characteristics",
};

struct log_pg_list *lookup_log_pg(struct list_head *l, uint8_t page, uint8_t subpage) {
	struct log_pg_list *log_pg;

	MHVTL_DBG(3, "fetching log page (0x%02x - 0x%02x)", page, subpage);

	list_for_each_entry(log_pg, l, siblings) {
		if (log_pg->log_page_num == page && log_pg->log_subpage_num == subpage) {
			MHVTL_DBG(2, "log page (0x%02x - 0x%02x) found : %s", page, subpage, log_page_name(page));
			return log_pg;
		}
	}

	/* If no page found, ignore subpage */
	list_for_each_entry(log_pg, l, siblings) {
		if (log_pg->log_page_num == page) {
			MHVTL_DBG(2, "log page (0x%02x - 0x%02x) found but wrong supbage: %s", page, subpage, log_page_name(page));
			return log_pg;
		}
	}

	MHVTL_DBG(3, "log page (0x%02x - 0x%02x) not found", page, subpage);

	return NULL;
}

int alloc_log_page(struct lu_phy_attr *lu,
				   uint8_t page, uint8_t subpage,
				   init_pg_fn init_log_pg,
				   size_t	  pg_size) {
	struct log_pg_list *log_pg;
	int					creation = 0;

	MHVTL_DBG(3, "%p : Allocate log page (0x%02x - 0x%02x), size %d",
			  &lu->log_pg, page, subpage, (int)pg_size);

	/* Getting the entry, create it if does not exist */
	log_pg = lookup_log_pg(&lu->log_pg, page, subpage);
	if (!log_pg) {
		creation = 1;
		log_pg	 = malloc(sizeof(struct log_pg_list));
	}

	if (log_pg) {
		log_pg->log_page_num	= page;
		log_pg->log_subpage_num = subpage;
		log_pg->size			= pg_size;
		log_pg->p				= malloc(pg_size);
		if (log_pg->p) {
			init_log_pg(log_pg->p);
			put_unaligned_be16(pg_size - sizeof(struct log_pg_header), /* Setting the real len of the log page */
							   &((struct log_pg_header *)log_pg->p)->len);
			if (creation)
				list_add_tail(&log_pg->siblings, &lu->log_pg);
			return 0;
		} else {
			MHVTL_ERR("Unable to malloc log page buffer (%zu)", pg_size);
			free(log_pg);
			return -ENOMEM;
		}
	}

	MHVTL_ERR("Unable to malloc log page entry (%zu)", pg_size);
	return -ENOMEM;
}

void dealloc_all_log_pages(struct lu_phy_attr *lu) {
	struct log_pg_list *lp, *ln;

	list_for_each_entry_safe(lp, ln, &lu->log_pg, siblings) {
		MHVTL_DBG(2, "Removing %s", log_page_name(lp->log_page_num));
		free(lp->p);
		list_del(&lp->siblings);
		free(lp);
	}
}

static void init_log_write_err_counter(void *log_ptr) {
	struct ErrorCounter_pg *pg = log_ptr;
	*pg						   = (struct ErrorCounter_pg){
		   LOG_PG_HEADER(WRITE_ERROR_COUNTER),
		   LOG_PARAM(0x0000, 0x60, err_correctedWODelay) = 0x00,
		   LOG_PARAM(0x0001, 0x60, err_correctedWDelay)	 = 0x00,
		   LOG_PARAM(0x0002, 0x60, totalReTry)			 = 0x00,
		   LOG_PARAM(0x0003, 0x60, totalErrorsCorrected) = 0x00,
		   LOG_PARAM(0x0004, 0x60, correctAlgorithm)	 = 0x00,
		   LOG_PARAM(0x0005, 0x60, bytesProcessed)		 = 0x00,
		   LOG_PARAM(0x0006, 0x60, uncorrectedErrors)	 = 0x00,
		   LOG_PARAM(0x8000, 0x60, readErrorsSinceLast)	 = 0x00,
		   LOG_PARAM(0x8001, 0x60, totalRawReadError)	 = 0x00,
		   LOG_PARAM(0x8002, 0x60, totalDropoutError)	 = 0x00,
		   LOG_PARAM(0x8003, 0x60, totalServoTracking)	 = 0x00,
	   };
}
int add_log_write_err_counter(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, WRITE_ERROR_COUNTER, NO_SUBPAGE,
						  init_log_write_err_counter, sizeof(struct ErrorCounter_pg));
}

static void init_log_read_err_counter(void *log_ptr) {
	struct ErrorCounter_pg *pg = log_ptr;
	*pg						   = (struct ErrorCounter_pg){
		   LOG_PG_HEADER(READ_ERROR_COUNTER),
		   LOG_PARAM(0x0000, 0x60, err_correctedWODelay) = 0x00,
		   LOG_PARAM(0x0001, 0x60, err_correctedWDelay)	 = 0x00,
		   LOG_PARAM(0x0002, 0x60, totalReTry)			 = 0x00,
		   LOG_PARAM(0x0003, 0x60, totalErrorsCorrected) = 0x00,
		   LOG_PARAM(0x0004, 0x60, correctAlgorithm)	 = 0x00,
		   LOG_PARAM(0x0005, 0x60, bytesProcessed)		 = 0x00,
		   LOG_PARAM(0x0006, 0x60, uncorrectedErrors)	 = 0x00,
		   LOG_PARAM(0x8000, 0x60, readErrorsSinceLast)	 = 0x00,
		   LOG_PARAM(0x8001, 0x60, totalRawReadError)	 = 0x00,
		   LOG_PARAM(0x8002, 0x60, totalDropoutError)	 = 0x00,
		   LOG_PARAM(0x8003, 0x60, totalServoTracking)	 = 0x00,
	   };
}
int add_log_read_err_counter(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, READ_ERROR_COUNTER, NO_SUBPAGE,
						  init_log_read_err_counter, sizeof(struct ErrorCounter_pg));
}

static void init_log_sequential_access(void *log_ptr) {
	struct SequentialAccessDevice_pg *pg = log_ptr;
	*pg									 = (struct SequentialAccessDevice_pg){
		 LOG_PG_HEADER(SEQUENTIAL_ACCESS_DEVICE),
		 LOG_PARAM(0x0000, 0x40, writeDataB4Compression) = 0x00,
		 LOG_PARAM(0x0001, 0x40, writeDataAfCompression) = 0x00,
		 LOG_PARAM(0x0002, 0x40, readDataB4Compression)	 = 0x00,
		 LOG_PARAM(0x0003, 0x40, readDataAfCompression)	 = 0x00,
		 LOG_PARAM(0x0004, 0x40, capacity_bop_eod)		 = 0x00,
		 LOG_PARAM(0x0005, 0x40, capacity_bop_ew)		 = 0x00,
		 LOG_PARAM(0x0006, 0x40, capacity_ew_leop)		 = 0x00,
		 LOG_PARAM(0x0007, 0x40, capacity_bop_curr)		 = 0x00,
		 LOG_PARAM(0x0008, 0x40, capacity_buffer)		 = 0x00,
		 LOG_PARAM(0x0100, 0x40, TapeAlert)				 = 0x00,
		 LOG_PARAM(0x8000, 0x40, mbytes_processed)		 = 0x00,
		 LOG_PARAM(0x8001, 0x40, load_cycle)			 = 0x00,
		 LOG_PARAM(0x8002, 0x40, clean_cycle)			 = 0x00,
	 };
}
int add_log_sequential_access(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, SEQUENTIAL_ACCESS_DEVICE, NO_SUBPAGE,
						  init_log_sequential_access, sizeof(struct SequentialAccessDevice_pg));
}

static void init_log_temperature_page(void *log_ptr) {
	struct Temperature_pg *pg = log_ptr;
	*pg						  = (struct Temperature_pg){
		  LOG_PG_HEADER(TEMPERATURE_PAGE),
		  LOG_PARAM(0x0000, 0x60, temperature) = 0x00,
	  };
}
int add_log_temperature_page(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, TEMPERATURE_PAGE, NO_SUBPAGE,
						  init_log_temperature_page, sizeof(struct Temperature_pg));
}

static void init_log_selftest_results(void *log_ptr) {
	struct SelfTestResults_pg *pg = log_ptr;
	*pg							  = (struct SelfTestResults_pg){
		  LOG_PG_HEADER(SELFTEST_RESULTS),
		  LOG_PARAM(0x0001, 0x00, data01) = {0},
		  LOG_PARAM(0x0002, 0x00, data02) = {0},
		  LOG_PARAM(0x0003, 0x00, data03) = {0},
		  LOG_PARAM(0x0004, 0x00, data04) = {0},
		  LOG_PARAM(0x0005, 0x00, data05) = {0},
		  LOG_PARAM(0x0006, 0x00, data06) = {0},
		  LOG_PARAM(0x0007, 0x00, data07) = {0},
		  LOG_PARAM(0x0008, 0x00, data08) = {0},
		  LOG_PARAM(0x0009, 0x00, data09) = {0},
		  LOG_PARAM(0x000a, 0x00, data0a) = {0},
		  LOG_PARAM(0x000b, 0x00, data0b) = {0},
		  LOG_PARAM(0x000c, 0x00, data0c) = {0},
		  LOG_PARAM(0x000d, 0x00, data0d) = {0},
		  LOG_PARAM(0x000e, 0x00, data0e) = {0},
		  LOG_PARAM(0x000f, 0x00, data0f) = {0},
		  LOG_PARAM(0x0010, 0x00, data10) = {0},
		  LOG_PARAM(0x0011, 0x00, data11) = {0},
		  LOG_PARAM(0x0012, 0x00, data12) = {0},
		  LOG_PARAM(0x0013, 0x00, data13) = {0},
		  LOG_PARAM(0x0014, 0x00, data14) = {0},
	  };
}
int add_log_selftest_results(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, SELFTEST_RESULTS, NO_SUBPAGE,
						  init_log_selftest_results, sizeof(struct SelfTestResults_pg));
}

static void init_log_volume_statistics(void *log_ptr) {
	struct VolumeStatistics_pg *pg = log_ptr;
	*pg							   = (struct VolumeStatistics_pg){
		   LOG_PG_HEADER(VOLUME_STATISTICS),
		   LOG_PARAM(0x0000, 0x03, PageValid)						  = 0x01,
		   LOG_PARAM(0x0001, 0x03, VolumeMounts)					  = 0x00,
		   LOG_PARAM(0x0002, 0x03, VolumeDatasetsWritten)			  = 0x00,
		   LOG_PARAM(0x0003, 0x03, RecoveredWriteDataErrors)		  = 0x00,
		   LOG_PARAM(0x0004, 0x03, UnrecoveredWriteDataErrors)		  = 0x00,
		   LOG_PARAM(0x0005, 0x03, WriteServoErrors)				  = 0x00,
		   LOG_PARAM(0x0006, 0x03, UnrecoveredWriteServoErrors)		  = 0x00,
		   LOG_PARAM(0x0007, 0x03, VolumeDatasetsRead)				  = 0x00,
		   LOG_PARAM(0x0008, 0x03, RecoveredReadErrors)				  = 0x00,
		   LOG_PARAM(0x0009, 0x03, UnrecoveredReadErrors)			  = 0x00,
		   LOG_PARAM(0x000C, 0x03, LastMountUnrecoveredWriteErrors)	  = 0x00,
		   LOG_PARAM(0x000D, 0x03, LastMountUnrecoveredReadErrors)	  = 0x00,
		   LOG_PARAM(0x000E, 0x03, LastMountMBWritten)				  = 0x00,
		   LOG_PARAM(0x000F, 0x03, LastMountMBRead)					  = 0x00,
		   LOG_PARAM(0x0010, 0x03, LifetimeMBWritten)				  = 0x00,
		   LOG_PARAM(0x0011, 0x03, LifetimeMBRead)					  = 0x00,
		   LOG_PARAM(0x0012, 0x03, LastLoadWriteCompressionRatio)	  = 0x00,
		   LOG_PARAM(0x0013, 0x03, LastLoadReadCompressionRatio)	  = 0x00,
		   LOG_PARAM(0x0014, 0x03, MediumMountTime)					  = {0},
		   LOG_PARAM(0x0015, 0x03, MediumReadyTime)					  = {0},
		   LOG_PARAM(0x0016, 0x03, TotalNativeCapacity)				  = htobe32(0xfffffffe),
		   LOG_PARAM(0x0017, 0x03, TotalUsedNativeCapacity)			  = htobe32(0xfffffffe),
		   LOG_PARAM(0x0018, 0x03, AppDesignCapacity)				  = 0x00,
		   LOG_PARAM(0x0019, 0x03, VolumeLifetimeRemaining)			  = 0x00,
		   LOG_PARAM(0x0040, 0x01, VolumeSerialNumber)				  = {0},
		   LOG_PARAM(0x0041, 0x01, TapeLotIdentifier)				  = {0},
		   LOG_PARAM(0x0042, 0x01, VolumeBarcode)					  = {0},
		   LOG_PARAM(0x0043, 0x01, VolumeManufacturer)				  = {0},
		   LOG_PARAM(0x0044, 0x01, VolumeLicenseCode)				  = {0},
		   LOG_PARAM(0x0045, 0x01, VolumePersonality)				  = {0},
		   LOG_PARAM(0x0080, 0x03, WriteProtect)					  = 0x00,
		   LOG_PARAM(0x0081, 0x03, WORM)							  = 0x00,
		   LOG_PARAM(0x0082, 0x03, TempExceeded)					  = 0x00,
		   LOG_PARAM(0x0101, 0x03, BOMPasses)						  = 0x00,
		   LOG_PARAM(0x0102, 0x03, MOTPasses)						  = 0x00,
		   LOG_PARAM(0x0200, 0x03, FirstEncryptedLogicalObj)		  = {{{0}}},
		   LOG_PARAM(0x0201, 0x03, FirstUnencryptedLogicalObj)		  = {{{0}}},
		   LOG_PARAM(0x0202, 0x03, ApproxNativeCapacityPartition)	  = {{{0}}},
		   LOG_PARAM(0x0203, 0x03, ApproxUsedNativeCapacityPartition) = {{{0}}},
		   LOG_PARAM(0x0204, 0x03, RemainingCapacityToEWPartition)	  = {{{0}}},
	   };
	for (int k = 0; k < MAX_PARTITIONS; k++) {
		pg->FirstEncryptedLogicalObj[k].header.len = sizeof(struct partition_record_size6) - 1;
		put_unaligned_be16(k, &pg->FirstEncryptedLogicalObj[k].header.partition_no);
		pg->FirstUnencryptedLogicalObj[k].header.len = sizeof(struct partition_record_size6) - 1;
		put_unaligned_be16(k, &pg->FirstUnencryptedLogicalObj[k].header.partition_no);
		pg->ApproxNativeCapacityPartition[k].header.len = sizeof(struct partition_record_size4) - 1;
		put_unaligned_be16(k, &pg->ApproxNativeCapacityPartition[k].header.partition_no);
		pg->ApproxUsedNativeCapacityPartition[k].header.len = sizeof(struct partition_record_size4) - 1;
		put_unaligned_be16(k, &pg->ApproxUsedNativeCapacityPartition[k].header.partition_no);
		pg->RemainingCapacityToEWPartition[k].header.len = sizeof(struct partition_record_size4) - 1;
		put_unaligned_be16(k, &pg->RemainingCapacityToEWPartition[k].header.partition_no);
	};
}
int add_log_volume_statistics(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, VOLUME_STATISTICS, NO_SUBPAGE,
						  init_log_volume_statistics, sizeof(struct VolumeStatistics_pg));
}

static void init_log_tape_alert(void *log_ptr) {
	struct TapeAlert_pg *pg = log_ptr;
	*pg						= (struct TapeAlert_pg){
		LOG_PG_HEADER(TAPE_ALERT),
	};
	for (int i = 0; i < 64; i++) {
		pg->TapeAlert[i] = (struct TapeAlert_flag){{0x00, i + 1, 0xc0, 1}, 0x00};
	}
}
int add_log_tape_alert(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, TAPE_ALERT, NO_SUBPAGE,
						  init_log_tape_alert, sizeof(struct TapeAlert_pg));
}

static void init_log_library_statistics(void *log_ptr) {
	struct LibraryStatistics_pg *pg = log_ptr;
	*pg								= (struct LibraryStatistics_pg){
		   LOG_PG_HEADER(TAPE_USAGE),
		   LOG_PARAM(0x0001, 0xc0, loaderMoves)		  = 0x00,
		   LOG_PARAM(0x0002, 0xc0, powerOns)		  = 0x00,
		   LOG_PARAM(0x0003, 0xc0, minutesOfOperation) = 0x00,
	   };
}
int add_log_library_statistics(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, TAPE_USAGE, NO_SUBPAGE,
						  init_log_library_statistics, sizeof(struct LibraryStatistics_pg));
}

static void init_log_device_statistics(void *log_ptr) {
	struct DeviceStatistics_pg *pg = log_ptr;
	*pg							   = (struct DeviceStatistics_pg){
		  LOG_PG_HEADER(DEVICE_STATISTICS),
		  LOG_PARAM(0x0000, 0xc0, lifetimeVolumeLoads)		   = 0x00,
		  LOG_PARAM(0x0001, 0xc0, lifetimeCleaningOperations)  = 0x00,
		  LOG_PARAM(0x0002, 0xc0, lifetimePowerOnHours)		   = 0x00,
		  LOG_PARAM(0x0003, 0xc0, lifetimeMediumMotionHours)   = 0x00,
		  LOG_PARAM(0x0004, 0xc0, lifetimeMetresProcessed)	   = 0x00,
		  LOG_PARAM(0x0008, 0xc0, motionHoursSinceLastClean)   = 0x00,
		  LOG_PARAM(0x0009, 0xc0, motionHoursSince2ndClean)	   = 0x00,
		  LOG_PARAM(0x000a, 0xc0, motionHoursSince3rdClean)	   = 0x00,
		  LOG_PARAM(0x0040, 0xc0, driveManufacturerSerial)	   = {0},
		  LOG_PARAM(0x0041, 0xc0, driveProductSerial)		   = {0},
		  LOG_PARAM(0x0081, 0xc0, mechanismOverTemperature)	   = 0x00,
	  };
}
int add_log_device_statistics(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, DEVICE_STATISTICS, NO_SUBPAGE,
						  init_log_device_statistics, sizeof(struct DeviceStatistics_pg));
}

static void init_log_tape_usage(void *log_ptr) {
	struct TapeUsage_pg *pg = log_ptr;
	*pg						= (struct TapeUsage_pg){
		LOG_PG_HEADER(TAPE_USAGE),
		LOG_PARAM(0x0001, 0xc0, volumeMounts)			 = 0x00,
		LOG_PARAM(0x0002, 0xc0, volumeDatasetsWritten)	 = 0x00,
		LOG_PARAM(0x0003, 0xc0, volWriteRetries)		 = 0x00,
		LOG_PARAM(0x0004, 0xc0, volWritePerms)			 = 0x00,
		LOG_PARAM(0x0005, 0xc0, volSuspendedWrites)		 = 0x00,
		LOG_PARAM(0x0006, 0xc0, volFatalSuspendedWrites) = 0x00,
		LOG_PARAM(0x0007, 0xc0, volDatasetsRead)		 = 0x00,
		LOG_PARAM(0x0008, 0xc0, volReadRetries)			 = 0x00,
		LOG_PARAM(0x0009, 0xc0, volReadPerms)			 = 0x00,
		LOG_PARAM(0x000a, 0xc0, volSuspendedReads)		 = 0x00,
		LOG_PARAM(0x000b, 0xc0, volFatalSuspendedReads)	 = 0x00,
	};
}
int add_log_tape_usage(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, TAPE_USAGE, NO_SUBPAGE,
						  init_log_tape_usage, sizeof(struct TapeUsage_pg));
}

static void init_log_device_status(void *log_ptr) {
	struct DeviceStatus_pg *pg = log_ptr;
	*pg						   = (struct DeviceStatus_pg){
		   LOG_PG_HEADER(DEVICE_STATUS),
		   LOG_PARAM(0x0000, 0x03, vhf) = {{0x01, 0x00, 0x00, 0x01}},
	   };
}
int add_log_device_status(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, DEVICE_STATUS, NO_SUBPAGE,
						  init_log_device_status, sizeof(struct DeviceStatus_pg));
}

static struct DeviceStatus_pg *lookup_device_status_pg(void) {
	struct log_pg_list *log_pg;

	log_pg = lookup_log_pg(&lunit.log_pg, DEVICE_STATUS, NO_SUBPAGE);
	if (!log_pg)
		return NULL;

	return (struct DeviceStatus_pg *)log_pg->p;
}

static void init_log_tape_capacity(void *log_ptr) {
	struct TapeCapacity_pg *pg = log_ptr;
	/* Capacities go on the wire big endian, so the placeholder these start out
	 * with has to be stored that way too - it was being assigned in host order.
	 * update_TapeCapacity() replaces them on every LOG SENSE.
	 */
	*pg						   = (struct TapeCapacity_pg){
		   LOG_PG_HEADER(TAPE_CAPACITY),
		   LOG_PARAM(0x0001, 0xc0, partition0remaining) = htobe32(0xfffffffe),
		   LOG_PARAM(0x0002, 0xc0, partition1remaining) = htobe32(0xfffffffe),
		   LOG_PARAM(0x0003, 0xc0, partition0maximum)	= htobe32(0xfffffffe),
		   LOG_PARAM(0x0004, 0xc0, partition1maximum)	= htobe32(0xfffffffe),
	   };
}
int add_log_tape_capacity(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, TAPE_CAPACITY, NO_SUBPAGE,
						  init_log_tape_capacity, sizeof(struct TapeCapacity_pg));
}

static void init_log_data_compression(void *log_ptr) {
	struct DataCompression_pg *pg = log_ptr;
	*pg							  = (struct DataCompression_pg){
		  LOG_PG_HEADER(DATA_COMPRESSION),
		  LOG_PARAM(0x0000, 0x40, ReadCompressionRatio)	 = 0x00,
		  LOG_PARAM(0x0001, 0x40, WriteCompressionRatio) = 0x00,
		  LOG_PARAM(0x0002, 0x40, MBytesToServer)		 = 0x00,
		  LOG_PARAM(0x0003, 0x40, BytesToServer)		 = 0x00,
		  LOG_PARAM(0x0004, 0x40, MBytesReadFromTape)	 = 0x00,
		  LOG_PARAM(0x0005, 0x40, BytesReadFromTape)	 = 0x00,
		  LOG_PARAM(0x0006, 0x40, MBytesFromServer)		 = 0x00,
		  LOG_PARAM(0x0007, 0x40, BytesFromServer)		 = 0x00,
		  LOG_PARAM(0x0008, 0x40, MBytesWrittenToTape)	 = 0x00,
		  LOG_PARAM(0x0009, 0x40, BytesWrittenToTape)	 = 0x00,
	  };
}
int add_log_data_compression(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, DATA_COMPRESSION, NO_SUBPAGE,
						  init_log_data_compression, sizeof(struct DataCompression_pg));
}

static void init_log_performance_characteristics(void *log_ptr) {
	struct PerformanceCharacteristics_pg *pg = log_ptr;
	*pg										 = (struct PerformanceCharacteristics_pg){
		 LOG_PG_HEADER(PERFORMANCE_CHARACTERISTICS),
		 LOG_PARAM(0x0000, 0x00, DriveEfficiency) = 0x00,
	 };
}
int add_log_performance_characteristics(struct lu_phy_attr *lu) {
	return alloc_log_page(lu, PERFORMANCE_CHARACTERISTICS, NO_SUBPAGE,
						  init_log_performance_characteristics, sizeof(struct PerformanceCharacteristics_pg));
}

/* Update MAM Accessible bit in LogPage 0x11 */
void set_lp_11_macc(int flag) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();
	if (lp)
		lp->vhf.b4.MACC = flag;
}

void set_lp_11_pamr(int flag) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();
	if (lp)
		lp->vhf.b4.PAMR = flag;
}

void set_lp11_compression(int flag) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();
	if (lp)
		lp->vhf.b4.CMPR = flag;
}

void set_lp_11_crqst(int flag) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();
	if (lp)
		lp->vhf.b4.CRQST = flag;
}

void set_lp_11_crqrd(int flag) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();
	if (lp)
		lp->vhf.b4.CRQRD = flag;
}

/* Update WriteProtect bit in LogPage 0x11 */
void set_lp_11_wp(int flag) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();
	if (lp)
		lp->vhf.b4.WRTP = flag;
}

void set_lp11_medium_present(int flag) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();
	if (!lp)
		return;

	lp->vhf.b5.MPRSNT = flag;

	if (!flag) {		   /* Clearing bit - also set state to unloaded */
		set_lp_11_macc(0); /* MAM Accessible */
		set_current_state(MHVTL_STATE_UNLOADED);
	}
}

#define SET_VOLSTAT_PARAM_H(paramCode, paramFlags, paramStruct)                               \
	do {                                                                                      \
		put_unaligned_be16((paramCode), header);                                              \
		((struct pc_header *)header)->flags = (paramFlags);                                   \
		((struct pc_header *)header)->len	= mam.num_partitions * sizeof(paramStruct);       \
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

/* The volume statistics page reports its megabyte counters as 10^6 bytes,
 * rounded up to the next megabyte - SSC parameter codes 000Eh through 0011h.
 * That is deliberately NOT the 2^20 that the capacity parameters in this same
 * page use through lu_priv->capacity_unit: the specification is explicit about
 * the unit for these four, and about the rounding, so it wins over the local
 * convention. One page, two senses of "MB", on the specification's say-so.
 */
static uint64_t volstat_megabytes(uint64_t bytes) {
	return (bytes + 999999) / 1000000;
}

/* The compression ratio parameters, 0012h and 0013h, are the ratio multiplied
 * by 100: 2.5:1 is reported as 250. Both are the initiator side over the media
 * side, which is the same arithmetic in each direction -
 *
 *     write   bytes from the application client / bytes written to the medium
 *     read    bytes returned to the application client / bytes read from the medium
 *
 * and both fields are two bytes, so the largest ratio that fits is 655.35:1.
 * That is not a theoretical limit here: a cartridge full of zeroes compresses
 * far past it, so the result is clamped rather than allowed to wrap. A wrapped
 * ratio looks like a plausible small number and would be believed.
 *
 * With nothing written or read there is no ratio to report, and the parameter
 * stays zero: a drive that has not been asked to compress anything has not
 * achieved 1:1, it has no answer.
 *
 * Note for anyone checking this against IBM's LTO SCSI Reference: Table 283
 * gives 0012h the read formula and 0013h the write formula, transposed against
 * their own names. Table 284, for the data compression page at 1Bh, has the
 * same two formulas the right way round. The names are what callers match on,
 * so the names win.
 */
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

/* The string parameters, 0040h to 0045h, are SPC-4 ASCII data fields (IBM LTO
 * SCSI Reference GA32-0928-07, 5.4.14.2.2, Table 281, p. 306), so they hold
 * only 20h-7Eh. The MAM keeps its strings NUL terminated: copy up to the NUL,
 * or the first byte outside that range, and pad the rest of the field with
 * ASCII spaces. Left-aligned, as the reference has the MAM ASCII attributes
 * they come from (5.5.1, Table 313, p. 347: "The ATTRIBUTE VALUE field
 * contains left-aligned ASCII data"; MEDIUM MANUFACTURER, 5.5.2.3.1, p. 352).
 * A source with nothing printable leaves the field as it is.
 * https://www.ibm.com/support/pages/system/files/inline-files/%5BAPPROVED%5D%20LTO%20SCSI%20Reference%20GA32-0928-07%20%28EXTERNAL%29.pdf
 */
static void volstat_ascii(uint8_t *field, size_t field_len, const uint8_t *src, size_t src_len) {
	size_t i;

	for (i = 0; i < field_len && i < src_len && src[i] >= 0x20 && src[i] <= 0x7e; i++)
		field[i] = src[i];
	if (i)
		memset(field + i, ' ', field_len - i);
}

/* Volume personality, 0045h: the medium type and the density it is formatted
 * at, in the layout Table 279 (GA32-0928-07, p. 303) gives for each LTO
 * generation:
 *
 *     LTO-5 to LTO-7   "Ultrium-" + generation               "Ultrium-5"
 *     LTO-8 to LTO-9   "LTO" + cartridge type + "G" + gen    "LTOL8G8", "LTOM8G8"
 *     LTO-10           "LTO" + cartridge type + density code "LTOLA62"
 *
 * The cartridge type is the VOLUME LABEL CARTRIDGE TYPE of the sense data
 * (5.2.31.1, p. 164). It is chosen from the MAM density code rather than the
 * media type: the reference maps each cartridge type to one density (MEDIUM
 * DENSITY CODE, 5.5.2.3.6, Table 318, p. 352), so an LTO-7 cartridge
 * formatted M8 (density 5Dh) reads "LTOM8G8".
 *
 * LTO-1 to LTO-4, the 40TB LTO-10 Premium cartridge (density 63h, which
 * GA32-0928-07 has no cartridge type for), cleaning, firmware, diagnostic
 * and NULL cartridges, and every non-LTO format have no documented value, and get none. HPE's Ultrium host
 * interface guides list 0045h but give no values, so HP drives report the
 * IBM ones.
 */
static void volstat_personality(uint8_t *field, size_t field_len) {
	char s[16] = "";
	int	 worm  = (mam.MediumType == MEDIA_TYPE_WORM);

	if (mam.MediumType != MEDIA_TYPE_DATA && !worm)
		return;

	switch (mam.MediumDensityCode) {
	case medium_density_code_lto5:
		strcpy(s, "Ultrium-5");
		break;
	case medium_density_code_lto6:
		strcpy(s, "Ultrium-6");
		break;
	case medium_density_code_lto7:
		strcpy(s, "Ultrium-7");
		break;
	case medium_density_code_lto8_m8:
		strcpy(s, "LTOM8G8");
		break;
	case medium_density_code_lto8:
		strcpy(s, worm ? "LTOLYG8" : "LTOL8G8");
		break;
	case medium_density_code_lto9:
		strcpy(s, worm ? "LTOLZG9" : "LTOL9G9");
		break;
	case medium_density_code_lto10:
		snprintf(s, sizeof(s), "LTO%s%02X", worm ? "LH" : "LA",
				 mam.MediumDensityCode);
		break;
	default:
		return;
	}
	volstat_ascii(field, field_len, (uint8_t *)s, strlen(s));
}

/* A count for a two byte parameter, which stops at its largest value */
static uint16_t error_count16(uint32_t count) {
	return count > UINT16_MAX ? UINT16_MAX : count;
}

/* Count a medium error reported to the initiator: on the cartridge, for the
 * volume totals of pages 17h and 30h, and in the drive.
 */
void count_medium_error(enum medium_error error) {
	uint32_t total = get_unaligned_be32(&mam.medium_errors[error]);

	if (total < UINT32_MAX)
		put_unaligned_be32(total + 1, &mam.medium_errors[error]);
	if (lu_ssc.load_errors[error] < UINT32_MAX)
		lu_ssc.load_errors[error]++;
	if (lu_ssc.counter_errors[error] < UINT32_MAX)
		lu_ssc.counter_errors[error]++;
}

/* The Write (02h) or Read (03h) Error Counter page */
void update_ErrorCounter(struct ErrorCounter_pg *pg, enum medium_error unrecovered,
						 enum medium_error recovered) {
	put_unaligned_be32(lu_ssc.counter_errors[recovered], &pg->totalErrorsCorrected);
	put_unaligned_be32(lu_ssc.counter_errors[unrecovered], &pg->uncorrectedErrors);
}

/* Rewriting the page with the real number of partitions.
 * Returns the total packed page size in bytes. */
size_t update_VolumeStatistics(struct VolumeStatistics_pg *pg, struct priv_lu_ssc *lu_priv) {
	uint8_t *header;
	uint64_t cap __attribute__((unused)); /* fixme : should be used instead of telling max cap */
	int		 i;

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

	/* What the loaded cartridge is: its serial number, barcode, maker and
	 * personality. pg is a fresh copy of the template, where these are zero,
	 * so with no cartridge loaded nothing is left over from the last one.
	 *
	 * 0041h (tape lot identifier) and 0044h (volume license code) have no
	 * counterpart in the MAM and stay zero.
	 */
	if (get_tape_load_status() == TAPE_LOADED) {
		volstat_ascii(pg->VolumeSerialNumber, sizeof(pg->VolumeSerialNumber),
					  mam.MediumSerialNumber, sizeof(mam.MediumSerialNumber));
		volstat_ascii(pg->VolumeBarcode, sizeof(pg->VolumeBarcode),
					  mam.Barcode, sizeof(mam.Barcode));
		volstat_ascii(pg->VolumeManufacturer, sizeof(pg->VolumeManufacturer),
					  mam.MediumManufacturer, sizeof(mam.MediumManufacturer));
		volstat_personality(pg->VolumePersonality, sizeof(pg->VolumePersonality));
	}

	/* First partition dependant parameter */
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

	/* The capacity of the volume as a whole, and how much of it is in use, in
	 * the same units as the per-partition figures below. Both were left at a
	 * placeholder, and one which had been assigned in host byte order at that.
	 */
	if (get_tape_load_status() == TAPE_LOADED) {
		uint64_t total = 0;
		uint64_t used  = 0;

		for (i = 0; i < mam.num_partitions; ++i) {
			total += medium_partition_capacity(lu_priv->pm->lu, i);
			used += partition_data_offset(i);
		}

		put_unaligned_be32(total / lu_priv->capacity_unit, &pg->TotalNativeCapacity);
		put_unaligned_be32(used / lu_priv->capacity_unit, &pg->TotalUsedNativeCapacity);
	}

	/* h_ApproxNativeCapacityPartition */
	header += sizeof(struct pc_header) + ((struct pc_header *)header)->len;
	SET_VOLSTAT_PARAM_H4(0x0202, 0x03);
	if (get_tape_load_status() == TAPE_LOADED) {
		for (i = 0; i < mam.num_partitions; ++i) {
			struct partition_record_size4 *p_header =
				((struct partition_record_size4 *)(header + sizeof(struct pc_header))) + i;
			cap = medium_partition_capacity(lu_priv->pm->lu, i) / lu_priv->capacity_unit;
			put_unaligned_be32(cap, &p_header->data);
			MHVTL_DBG(1, "approx native capacity for partition %d : %u",
					  i, get_unaligned_be32(&p_header->data));
		}
	}

	/* h_ApproxUsedNativeCapacityPartition */
	header += sizeof(struct pc_header) + ((struct pc_header *)header)->len;
	SET_VOLSTAT_PARAM_H4(0x0203, 0x03);
	for (i = 0; i < mam.num_partitions; ++i) {
		struct partition_record_size4 *p_header =
			((struct partition_record_size4 *)(header + sizeof(struct pc_header))) + i;
		cap = partition_data_offset(i) / lu_priv->capacity_unit;
		put_unaligned_be32(cap, &p_header->data);
		MHVTL_DBG(1, "approx used native capacity for partition %d : %u",
				  i, get_unaligned_be32(&p_header->data));
	}

	/* h_RemainingCapacityToEWPartition */
	header += sizeof(struct pc_header) + ((struct pc_header *)header)->len;
	SET_VOLSTAT_PARAM_H4(0x0204, 0x03);
	if (get_tape_load_status() == TAPE_LOADED) {
		for (i = 0; i < mam.num_partitions; ++i) {
			struct partition_record_size4 *p_header =
				((struct partition_record_size4 *)(header + sizeof(struct pc_header))) + i;
			uint64_t part = medium_partition_capacity(lu_priv->pm->lu, i);
			uint64_t used = partition_data_offset(i) + lu_priv->early_warning_sz;

			cap = (used < part) ? (part - used) / lu_priv->capacity_unit : 0;
			put_unaligned_be32(cap, &p_header->data);
			MHVTL_DBG(1, "remaining capacity to EW for partition %d : %u",
					  i, get_unaligned_be32(&p_header->data));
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

/* Only valid for SSC devices */
int update_TapeAlert(uint64_t flags) {
	struct SequentialAccessDevice_pg *sad;
	struct log_pg_list				 *l;
	uint64_t						  ta;

	l = lookup_log_pg(&lunit.log_pg, SEQUENTIAL_ACCESS_DEVICE, NO_SUBPAGE);
	if (l) {
		sad = (struct SequentialAccessDevice_pg *)l->p;
		ta	= get_unaligned_be64(&sad->TapeAlert);
		MHVTL_DBG(2, "Adding flags: %.8x %.8x to %.8x %.8x",
				  (uint32_t)(flags >> 32) & 0xffffffff,
				  (uint32_t)flags & 0xffffffff,
				  (uint32_t)(ta >> 32) & 0xffffffff,
				  (uint32_t)ta & 0xffffffff);
		set_TapeAlert(ta | flags);
		if (flags & 1L << 19) /* Clean Now (required) */
			set_lp_11_crqrd(1);
		else
			set_lp_11_crqrd(0);
		if (flags & 1L << 20) /* Clean Periodic (requested) */
			set_lp_11_crqst(1);
		else
			set_lp_11_crqst(0);

		return 0;
	}
	return -1;
}

int set_TapeAlert(uint64_t flags) {
	struct SequentialAccessDevice_pg *sad;
	struct TapeAlert_pg				 *ta;
	struct DeviceStatus_pg			 *ds;
	struct log_pg_list				 *l;
	int								  i;

	/* Set LP 0x11 'TAFC' bit (TapeAlert Flag Changed) */
	ds = lookup_device_status_pg();
	if (ds) {
		if (flags) {
			ds->vhf.b7.TAFC = 1;
			MHVTL_DBG(2, "Setting TAFC bit true");
		} else {
			ds->vhf.b7.TAFC = 0;
			MHVTL_DBG(3, "Not setting TAFC bit as flags is zero");
		}
	}

	l = lookup_log_pg(&lunit.log_pg, TAPE_ALERT, NO_SUBPAGE);
	if (!l)
		return -1;

	ta = (struct TapeAlert_pg *)l->p;

	MHVTL_DBG(2, "Setting TapeAlert flags 0x%.8x %.8x",
			  (uint32_t)(flags >> 32) & 0xffffffff,
			  (uint32_t)flags & 0xffffffff);

	for (i = 0; i < 64; i++)
		ta->TapeAlert[i].value = (flags & (1ull << i)) ? 1 : 0;

	/* Don't treat not having a SEQUENTIAL ACCESS DEVICE log page
	 * as fatal (e.g. SMC devices)
	 */
	l = lookup_log_pg(&lunit.log_pg, SEQUENTIAL_ACCESS_DEVICE, NO_SUBPAGE);
	if (l) {
		sad = (struct SequentialAccessDevice_pg *)l->p;
		put_unaligned_be64(flags, &sad->TapeAlert);
	}
	if (flags & 1L << 19) /* Clean Now (required) */
		set_lp_11_crqrd(1);
	else
		set_lp_11_crqrd(0);
	if (flags & 1L << 20) /* Clean Periodic (requested) */
		set_lp_11_crqst(1);
	else
		set_lp_11_crqst(0);

	return 0;
}

void update_TapeUsage(struct TapeUsage_pg *b) {
	uint64_t datasets = count_filemarks(-1);
	uint64_t load_count;

	/* if we have more than 1 filemark,
	 * most apps write 2 filemarks to flag EOD
	 * So, lets subtract one from the filemark count to
	 * present a more accurate 'Data Set' count
	 */
	if (datasets > 1)
		datasets--;

	load_count = get_unaligned_be64(&lu_ssc.mamp->LoadCount);
	put_unaligned_be32(load_count, &b->volumeMounts);

	put_unaligned_be64(datasets, &b->volumeDatasetsWritten);

	put_unaligned_be32(get_unaligned_be32(&mam.medium_errors[MEDIUM_ERROR_WRITE_RECOVERED]),
					   &b->volWriteRetries);
	put_unaligned_be16(error_count16(get_unaligned_be32(&mam.medium_errors[MEDIUM_ERROR_WRITE_UNRECOVERED])),
					   &b->volWritePerms);
	put_unaligned_be32(get_unaligned_be32(&mam.medium_errors[MEDIUM_ERROR_READ_RECOVERED]),
					   &b->volReadRetries);
	put_unaligned_be16(error_count16(get_unaligned_be32(&mam.medium_errors[MEDIUM_ERROR_READ_UNRECOVERED])),
					   &b->volReadPerms);
}

/*
 * Capacity of 'partition' in the units this drive reports capacities in.
 * Zero for a partition which does not exist on the loaded medium.
 */
static uint32_t partition_capacity_units(int partition) {
	uint64_t cap = medium_partition_capacity(lu_ssc.pm->lu, partition);

	return (uint32_t)(cap / lu_ssc.capacity_unit);
}

/*
 * How much of 'partition' is still free, in the same units. Subtracting what
 * has been written to that partition, not to the medium as a whole.
 */
static uint32_t partition_remaining_units(int partition) {
	uint64_t cap  = medium_partition_capacity(lu_ssc.pm->lu, partition);
	uint64_t used = partition_data_offset(partition);

	if (used >= cap)
		return 0;

	return (uint32_t)((cap - used) / lu_ssc.capacity_unit);
}

void update_TapeCapacity(struct TapeCapacity_pg *pg) {
	if (get_tape_load_status() == TAPE_LOADED) {
		put_unaligned_be32(partition_remaining_units(0), &pg->partition0remaining);
		put_unaligned_be32(partition_remaining_units(1), &pg->partition1remaining);

		put_unaligned_be32(partition_capacity_units(0), &pg->partition0maximum);
		put_unaligned_be32(partition_capacity_units(1), &pg->partition1maximum);
	} else {
		pg->partition0remaining = 0;
		pg->partition0maximum	= 0;
		pg->partition1remaining = 0;
		pg->partition1maximum	= 0;
	}
}

void update_SequentialAccessDevice(struct SequentialAccessDevice_pg *sa) {
	put_unaligned_be64(lu_ssc.bytesWritten_I,
					   &sa->writeDataB4Compression);
	put_unaligned_be64(lu_ssc.bytesWritten_M,
					   &sa->writeDataAfCompression);
	put_unaligned_be64(lu_ssc.bytesRead_M,
					   &sa->readDataB4Compression);
	put_unaligned_be64(lu_ssc.bytesRead_I,
					   &sa->readDataAfCompression);

	/* Values in MBytes */
	if (get_tape_load_status() == TAPE_LOADED) {
		put_unaligned_be32(lu_ssc.max_capacity >> 20,
						   &sa->capacity_bop_eod);
		put_unaligned_be32(lu_ssc.early_warning_position >> 20,
						   &sa->capacity_bop_ew);
		put_unaligned_be32(lu_ssc.early_warning_sz >> 20,
						   &sa->capacity_ew_leop);
		put_unaligned_be32(current_tape_offset() >> 20,
						   &sa->capacity_bop_curr);
	} else {
		put_unaligned_be32(0xffffffff, &sa->capacity_bop_eod);
		put_unaligned_be32(0xffffffff, &sa->capacity_bop_ew);
		put_unaligned_be32(0xffffffff, &sa->capacity_ew_leop);
		put_unaligned_be32(0xffffffff, &sa->capacity_bop_curr);
	}
}

void set_current_state(int s) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();

	current_state = s;

	/* Now translate the 'mhVTL' state into DT Device Activity values */
	if (lp) {
		switch (s) {
		case MHVTL_STATE_UNLOADED:
			lp->vhf.b6 = 0;
			break;
		case MHVTL_STATE_LOADING:
			lp->vhf.b6 = 2;
			break;
		case MHVTL_STATE_LOADING_CLEAN:
			lp->vhf.b6 = 1;
			break;
		case MHVTL_STATE_LOADING_WORM:
			lp->vhf.b6 = 2;
			break;
		case MHVTL_STATE_LOADED:
			lp->vhf.b6 = 0;
			break;
		case MHVTL_STATE_LOADED_IDLE:
			lp->vhf.b6 = 0;
			break;
		case MHVTL_STATE_LOAD_FAILED:
			lp->vhf.b6 = 0;
			set_lp_11_macc(0); /* MAM Accessible - False */
			break;
		case MHVTL_STATE_REWIND:
			lp->vhf.b6 = 0x8;
			break;
		case MHVTL_STATE_POSITIONING:
			lp->vhf.b6 = 0x7;
			break;
		case MHVTL_STATE_LOCATE:
			lp->vhf.b6 = 0x7;
			break;
		case MHVTL_STATE_READING:
			lp->vhf.b6 = 0x5;
			break;
		case MHVTL_STATE_WRITING:
			lp->vhf.b6 = 0x6;
			break;
		case MHVTL_STATE_UNLOADING:
			lp->vhf.b6 = 0x3;
			break;
		case MHVTL_STATE_ERASE:
			lp->vhf.b6 = 0x9;
			break;
		case MHVTL_STATE_VERIFY:
			lp->vhf.b6 = 0x4;
			break;
		}
	}
}

/* FIXME: Add VHF log page stuff here */
int get_tape_load_status(void) {
	return lu_ssc.load_status;
}

void set_tape_load_status(int s) {
	struct DeviceStatus_pg *lp = lookup_device_status_pg();

	lu_ssc.load_status = s;

	if (lp) {
		switch (s) {
		case TAPE_UNLOADED:
			lp->vhf.b5.INXTN   = 1; /* In transition */
			lp->vhf.b5.MSTD	   = 0; /* Medium seated */
			lp->vhf.b5.MTHRD   = 0; /* Medium threaded */
			lp->vhf.b5.MOUNTED = 0; /* Medium mounted */
			lp->vhf.b5.MPRSNT  = 0; /* Medium Present */
			lp->vhf.b5.RAA	   = 1; /* Robotic access allowed */
			lp->vhf.b5.INXTN   = 0; /* Completed updates */
			set_lp_11_macc(0);		/* MAM Accessible */
			break;
		case TAPE_LOADED:
			lp->vhf.b5.INXTN   = 1; /* In transition */
			lp->vhf.b5.MSTD	   = 1; /* Medium seated */
			lp->vhf.b5.MTHRD   = 1; /* Medium threaded */
			lp->vhf.b5.MOUNTED = 1; /* Medium mounted */
			lp->vhf.b5.MPRSNT  = 1; /* Medium Present */
			lp->vhf.b5.RAA	   = 1; /* Robotic access allowed */
			lp->vhf.b5.INXTN   = 0; /* Completed updates */
			set_lp_11_macc(1);		/* MAM Accessible */
			break;
		case TAPE_LOADING:
			lp->vhf.b5.INXTN   = 1; /* In transition */
			lp->vhf.b5.MSTD	   = 1; /* Medium seated */
			lp->vhf.b5.MTHRD   = 0; /* Medium threaded */
			lp->vhf.b5.MOUNTED = 0; /* Medium mounted */
			lp->vhf.b5.MPRSNT  = 1; /* Medium Present */
			lp->vhf.b5.RAA	   = 1; /* Robotic access allowed */
			lp->vhf.b5.INXTN   = 0; /* Completed updates */
			set_lp_11_macc(0);		/* MAM Accessible */
			break;
		}
	}
}
