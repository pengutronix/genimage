/*
 * Copyright (c) 2025-2026 Tomas Mudrunka <harviecz@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2
 * as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * MDRAID Superblock generator
 * This should create valid mdraid superblock for raid1 with 1 device (more devices can be added once mounted).
 * Unlike mdadm this works completely in userspace and does not need kernel to create the ondisk structures.
 * It is still very basic, but following seems to be working:
 *
 * mdadm --examine test.img
 * losetup /dev/loop1 test.img
 * mdadm --assemble md /dev/loop1
 *
 * Some docs:
 * https://raid.wiki.kernel.org/index.php/RAID_superblock_formats#Sub-versions_of_the_version-1_superblock
 * https://docs.huihoo.com/doxygen/linux/kernel/3.7/md__p_8h_source.html
 */

#include <confuse.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <linux/raid/md_p.h>

#include "genimage.h"

/* Max sectors reserved for the write-intent bitmap area */
#define BITMAP_SECTORS_MAX 256
/* (should be divisible by 8 sectors to keep 4kB alignment) */
#define MDRAID_ALIGN_BYTES 8 * 512

/*
 * Array creation timestamp has to be identical across all the raid members,
 * so we share it between invocations
 */
static time_t mdraid_time = 0;

/*
 * bitmap structures:
 * Taken from Linux kernel drivers/md/md-bitmap.h
 * (Currently it's missing from linux-libc-dev debian package, so cannot be simply included)
 */

/* clang-format off */
#ifndef BITMAP_MAGIC
#define BITMAP_MAGIC 0x6d746962 // This is actualy just char string saying "bitm" :-)

/* use these for bitmap->flags and bitmap->sb->state bit-fields */
enum bitmap_state {
	BITMAP_STALE	   = 1,  /* the bitmap file is out of date or had -EIO */
	BITMAP_WRITE_ERROR = 2, /* A write error has occurred */
	BITMAP_HOSTENDIAN  =15,
};

/* the superblock at the front of the bitmap file -- little endian */
typedef struct bitmap_super_s {
	__le32 magic;        /*  0  BITMAP_MAGIC */
	__le32 version;      /*  4  the bitmap major for now, could change... */
	__u8  uuid[16];      /*  8  128 bit uuid - must match md device uuid */
	__le64 events;       /* 24  event counter for the bitmap (1)*/
	__le64 events_cleared;/*32  event counter when last bit cleared (2) */
	__le64 sync_size;    /* 40  the size of the md device's sync range(3) */
	__le32 state;        /* 48  bitmap state information */
	__le32 chunksize;    /* 52  the bitmap chunk size in bytes */
	__le32 daemon_sleep; /* 56  seconds between disk flushes */
	__le32 write_behind; /* 60  number of outstanding write-behind writes */
	__le32 sectors_reserved; /* 64 number of 512-byte sectors that are
				  * reserved for the bitmap. */
	__le32 nodes;        /* 68 the maximum number of nodes in cluster. */
	__u8 cluster_name[64]; /* 72 cluster name to which this md belongs */
	__u8  pad[256 - 136]; /* set to zero */
} bitmap_super_t;
/* clang-format on */

/*
 * notes:
 * (1) This event counter is updated before the eventcounter in the md superblock
 *    When a bitmap is loaded, it is only accepted if this event counter is equal
 *    to, or one greater than, the event counter in the superblock.
 * (2) This event counter is updated when the other one is *if*and*only*if* the
 *    array is not degraded.  As bits are not cleared when the array is degraded,
 *    this represents the last time that any bits were cleared.
 *    If a device is being added that has an event count with this value or
 *    higher, it is accepted as conforming to the bitmap.
 * (3)This is the number of sectors represented by the bitmap, and is the range that
 *    resync happens across.  For raid1 and raid5/6 it is the size of individual
 *    devices.  For raid10 it is the size of the array.
 */
#endif //BITMAP_MAGIC

/* Superblock struct sanity check */
ct_assert(offsetof(struct mdp_superblock_1, data_offset) == 128);
ct_assert(offsetof(struct mdp_superblock_1, utime) == 192);
ct_assert(sizeof(struct mdp_superblock_1) == 256);

/* This structure is used to store mdraid state data in handler_priv */
typedef struct mdraid_img_s {
	/* Partition of data to be imported to raid */
	struct partition img_data_part;
	/* Partition of parent raid image (we can inherit config from it) */
	struct partition img_parent_part;
	/* Images for aforementioned partitions */
	struct image *img_data;
	/* Dtto */
	struct image *img_parent;
	/* Actual mdraid superblock that is gonna be stored on disk */
	struct mdp_superblock_1 *sb;
	size_t superblock_size;
	/* Actual bitmap superblock that is gonna be stored on disk */
	bitmap_super_t bsb;
	/* This is counter used by slave devices to take roles */
	__u16 last_role;
	/* Metadata sub-version string, e.g. "1.0" or "1.2" */
	const char *metadata;
	/* On-disk layout in 512-byte sectors */
	__u64 reserve_sectors;
	__u64 data_offset;
	__u64 data_size;
	__u64 super_offset;
	__s32 bitmap_offset;
	__s32 bblog_offset;
} mdraid_img_t;

/* Calculate on disk layout/offsets based on metadata version */
static int mdraid_calc_layout(struct image *image)
{
	mdraid_img_t *md = image->handler_priv;
	const char *metadata = md->metadata;
	__u64 dev_sectors = image->size / 512;

	if (!metadata || !strcmp(metadata, "1") || !strcmp(metadata, "1.2")) {
		/* metadata 1.2, superblock 4K from start of device - sane default */
		md->metadata = "1.2"; /* ensure we log full metadata version when "1" is entered */
		md->data_offset = 2048;
		md->reserve_sectors = md->data_offset;
		md->super_offset = 8;
		md->bitmap_offset = 8;
		md->bblog_offset = md->bitmap_offset + BITMAP_SECTORS_MAX + 8;
		if (image->size) {
			if (dev_sectors < md->reserve_sectors) {
				image_error(image, "MDRAID image too small for 1.2 metadata.\n");
				return 1;
			}
			md->data_size = dev_sectors - md->reserve_sectors;
		}
	} else if (!strcmp(metadata, "1.0")) {
		/* metadata 1.0, superblock near end of device - needed for UEFI boot */
		md->reserve_sectors = BITMAP_SECTORS_MAX + 8 + 16;
		md->data_offset = 0;
		md->bitmap_offset = -(__s32)(BITMAP_SECTORS_MAX + 8);
		md->bblog_offset = -8;
		if (image->size) {
			if (dev_sectors < md->reserve_sectors) {
				image_error(image, "MDRAID image too small for 1.0 metadata at end of device.\n");
				return 1;
			}
			md->super_offset = (dev_sectors - 16) & ~7ULL;
			md->data_size = md->super_offset + md->bitmap_offset;
		}
	} else {
		image_error(image, "MDRAID unsupported metadata '%s' (supported: 1.0, 1.2).\n", metadata);
		return 1;
	}

	return 0;
}

static unsigned int calc_sb_1_csum(struct mdp_superblock_1 *sb)
{
	unsigned int disk_csum, csum;
	unsigned long long newcsum;
	int size = sizeof(*sb) + __le32_to_cpu(sb->max_dev) * 2;
	unsigned int *isuper = (unsigned int *)sb;

	/* Temporarily set checksum in struct to 0 while remembering original value */
	disk_csum = sb->sb_csum;
	sb->sb_csum = 0;
	newcsum = 0;
	for (; size >= 4; size -= 4) {
		newcsum += __le32_to_cpu(*isuper);
		isuper++;
	}

	if (size == 2)
		newcsum += __le16_to_cpu(*(unsigned short *)isuper);

	csum = (newcsum & 0xffffffff) + (newcsum >> 32);
	/* Set checksum in struct back to original value */
	sb->sb_csum = disk_csum;
	return __cpu_to_le32(csum);
}

static int mdraid_parse(struct image *image, cfg_t *cfg)
{
	mdraid_img_t *md = xzalloc(sizeof(mdraid_img_t));
	image->handler_priv = md;

	/* Common MDRAID subsystem init */
	if (!mdraid_time)
		mdraid_time = time(NULL);

	/* Sanity checks */
	int raid_level = cfg_getint(image->imagesec, "level");
	if (raid_level != 1) {
		image_error(image, "MDRAID Currently only supporting raid level 1 (mirror)!\n");
		return 1;
	}

	/* Register dependencies only; config/inheritance happens in setup() */
	md->img_parent_part.image = cfg_getstr(image->imagesec, "parent");
	if (md->img_parent_part.image) {
		/* Add parent partition as dependency (so it's built first) */
		list_add_tail(&md->img_parent_part.list, &image->partitions);
	} else {
		/* Find data partition to be put inside the array */
		md->img_data_part.image = cfg_getstr(image->imagesec, "image");

		/* Add data partition as dependency (so it's built first) */
		if (md->img_data_part.image)
			list_add_tail(&md->img_data_part.list, &image->partitions);
	}

	return 0;
}

static int mdraid_setup(struct image *image, cfg_t *cfg)
{
	mdraid_img_t *md = image->handler_priv;

	/* Inherit config from parent */
	if (md->img_parent_part.image) {
		/* Find parent image */
		md->img_parent = image_get(md->img_parent_part.image);
		if (!md->img_parent) {
			image_error(image, "MDRAID cannot find parent image to inherit metadata config from: %s\n",
				    md->img_parent_part.image);
			return 9;
		}

		/* Parent has to be the first member of the array, chaining is not supported */
		if (((mdraid_img_t *)md->img_parent->handler_priv)->img_parent_part.image) {
			image_error(image, "MDRAID parent image %s inherits from another image itself, use the first member of the array as parent.\n",
				    md->img_parent_part.image);
			return 10;
		}

		/* Inherit image size from parent */
		image_info(image, "MDRAID will inherit array metadata config from parent: %s\n",
			   md->img_parent->file);
		image->size = md->img_parent->size;

		/* Find data partition to be put inside the array */
		/* Data image is set up via the parent dependency chain */
		md->img_data_part.image = cfg_getstr(md->img_parent->imagesec, "image");
	}

	/* Inheriting from this parent if not NULL */
	mdraid_img_t *mdp = NULL;
	__u16 max_devices;

	/* Determine max_devices while considering possibility of inheritance from other image */
	if (md->img_parent) {
		mdp = md->img_parent->handler_priv;
		max_devices = __le32_to_cpu(mdp->sb->raid_disks);
	} else {
		max_devices = cfg_getint(image->imagesec, "devices");
	}

	/* Metadata version is inherited from parent */
	md->metadata = mdp ? mdp->metadata : cfg_getstr(image->imagesec, "metadata");

	/* Sets reserve_sectors (and full layout if size is already known) */
	if (mdraid_calc_layout(image))
		return 1;

	image_info(image, "MDRAID using metadata version %s.\n", md->metadata);

	/* Find data image and its metadata if data partition exists */
	if (md->img_data_part.image) {
		image_info(image, "MDRAID using data from: %s\n", md->img_data_part.image);
		md->img_data = image_get(md->img_data_part.image);
		if (!md->img_data) {
			image_error(image, "MDRAID cannot get image definition: %s\n", md->img_data_part.image);
			return 8;
		}
		if (image->size == 0)
			image->size = roundup(md->img_data->size + md->reserve_sectors * 512, MDRAID_ALIGN_BYTES);
		if (image->size < (md->img_data->size + md->reserve_sectors * 512)) {
			image_error(image, "MDRAID image too small to fit %s\n", md->img_data->file);
			return 3;
		}
	} else {
		image_info(image, "MDRAID is created without data.\n");
	}

	/* Make sure size is aligned */
	if (image->size != roundup(image->size, MDRAID_ALIGN_BYTES)) {
		image_error(image, "MDRAID image size has to be aligned to %d bytes!\n", MDRAID_ALIGN_BYTES);
		return 4;
	}

	/* Recompute size-dependent layout fields now that image->size is final */
	if (mdraid_calc_layout(image))
		return 1;

	/* Determine role of this device in array */
	__u16 role = cfg_getint(image->imagesec, "role");
	if (cfg_getint(image->imagesec, "role") == -1) {
		/* If role is -1 it should be autoassigned to parenting devices */
		if (mdp) {
			/* Take role from master and increment its counter */
			role = ++mdp->last_role;
		} else {
			/* Master has role of 0 */
			role = 0;
		}
		image_info(image, "MDRAID automaticaly assigned role %d.\n", role);
	}

	if (role > MD_DISK_ROLE_MAX) {
		image_error(image, "MDRAID role has to be >= 0 and <= %d.\n", MD_DISK_ROLE_MAX);
		return 6;
	}

	if (role >= max_devices) {
		image_error(image, "MDRAID role of this image has to be lower than total number of %d devices (roles are counted from 0).\n",
			    max_devices);
		return 5;
	}

	/* MD Superblock and Bitmap Superblock */
	md->superblock_size = sizeof(struct mdp_superblock_1) + max_devices * 2;
	struct mdp_superblock_1 *sb = md->sb = xzalloc(md->superblock_size);
	bitmap_super_t *bsb = &md->bsb;

	if (mdp) {
		/* We are inheriting the superblock in this case */
		memcpy(md->sb, mdp->sb, md->superblock_size);
		//memcpy(&md->bsb, &mdp->bsb, sizeof(bitmap_super_t));
	} else {
		/* We are not inheriting superblock, therefore we need to fully initialize the array */

		char *name = cfg_getstr(image->imagesec, "label");

		/* constant array information - 128 bytes */
		/* MD_SB_MAGIC: 0xa92b4efc - little endian. */
		sb->magic = __cpu_to_le32(MD_SB_MAGIC);
		/* Always 1 for 1.xx metadata version :-) */
		sb->major_version = __cpu_to_le32(1);
		/* bit 0 set if 'bitmap_offset' is meaningful */
		sb->feature_map = __cpu_to_le32(MD_FEATURE_BITMAP_OFFSET);
		/* always set to 0 when writing */
		sb->pad0 = 0;

		char *raid_uuid = cfg_getstr(image->imagesec, "raid-uuid");
		if (!raid_uuid)
			raid_uuid = uuid_random();
		/* user-space generated. U8[16] */
		uuid_parse(raid_uuid, sb->set_uuid);

		strncpy(sb->set_name, name, 32);
		/* set and interpreted by user-space. CHAR[32] */
		sb->set_name[31] = 0;

		long int timestamp = cfg_getint(image->imagesec, "timestamp");
		if (timestamp >= 0) {
			sb->ctime = __cpu_to_le64(timestamp & 0xffffffffff);
		} else {
			/* lo 40 bits are seconds, top 24 are microseconds or 0 */
			sb->ctime = __cpu_to_le64(mdraid_time & 0xffffffffff);
		}

		/* -4 (multipath), -1 (linear), 0,1,4,5 */
		sb->level = __cpu_to_le32(1);
		/* only for raid5 and raid10 currently */
		// sb->layout;
		/* used size of component devices, in 512byte sectors */
		sb->size = __cpu_to_le64(md->data_size);

		/* in 512byte sectors - not used in raid 1 */
		sb->chunksize = 0;
		sb->raid_disks = __cpu_to_le32(max_devices);
	}

	/*
	 * sectors after start of superblock that bitmap starts
	 * NOTE: signed, so bitmap can be before superblock
	 * only meaningful of feature_map[0] is set.
	 */
	sb->bitmap_offset = __cpu_to_le32((unsigned)md->bitmap_offset);

	/* constant this-device information - 64 bytes */
	/* sector start of data, often 0 */
	sb->data_offset = __cpu_to_le64(md->data_offset);
	/* sectors in this device that can be used for data */
	sb->data_size = __cpu_to_le64(md->data_size);
	/* sector start of this superblock */
	sb->super_offset = __cpu_to_le64(md->super_offset);

	/* permanent identifier of this  device - not role in raid (They can be equal tho). */
	sb->dev_number = __cpu_to_le32(role);
	/* number of read errors that were corrected by re-writing */
	sb->cnt_corrected_read = 0;

	char *disk_uuid = cfg_getstr(image->imagesec, "disk-uuid");
	if (!disk_uuid)
		disk_uuid = uuid_random();
	/* user-space setable, ignored by kernel U8[16] */
	uuid_parse(disk_uuid, sb->device_uuid);

	/* per-device flags.  Only two defined... */
	sb->devflags = 0;
	/* mask for writemostly flag in above */
	//#define WriteMostly1	1
	/* Should avoid retries and fixups and just fail */
	//#define FailFast1	2

	/*
	 * Bad block log.  If there are any bad blocks the feature flag is set.
	 * If offset and size are non-zero, that space is reserved and available
	 */
	/* shift from sectors to badblock size, typicaly 9-12 (shift by 9 is equal to 512 sectors per badblock) */
	sb->bblog_shift = 9;
	/* number of sectors reserved for list */
	sb->bblog_size = __cpu_to_le16(8);
	/* sector offset from superblock to bblog, signed - not unsigned */
	sb->bblog_offset = __cpu_to_le32((unsigned)md->bblog_offset);

	/* array state information - 64 bytes */
	/* 40 bits second, 24 bits microseconds */
	sb->utime = sb->ctime;
	/* incremented when superblock updated */
	sb->events = 0;
	/* data before this offset (from data_offset) known to be in sync */
	sb->resync_offset = 0;
	/* size of devs[] array to consider */
	sb->max_dev = __cpu_to_le32(max_devices);
	/* set to 0 when writing */
	// pad3[64-32];

	/*
	 * device state information. Indexed by dev_number.
	 * 2 bytes per device
	 * Note there are no per-device state flags. State information is rolled
	 * into the 'roles' value.  If a device is spare or faulty, then it doesn't
	 * have a meaningful role.
	 */
	/* role in array, or 0xffff for a spare, or 0xfffe for faulty */
	__le16 *dev_roles = (__le16 *)((char *)sb + sizeof(struct mdp_superblock_1));
	/* All devices in array are set as inactive initialy */
	//memset(dev_roles, 0xFF, max_devices*2);
	/* All devices are assigned roles equal to their dev_number initialy */
	for (int i = 0; i < max_devices; i++) {
		/* Assign active role to all devices */
		dev_roles[i] = __cpu_to_le16(i);
	}

	/* Calculate superblock checksum */
	sb->sb_csum = calc_sb_1_csum(sb);

	/* Prepare bitmap superblock (bitmaps don't have checksums for performance reasons) */
	/* 0  BITMAP_MAGIC - This is actualy just char string saying "bitm" :-) */
	bsb->magic = __cpu_to_le32(BITMAP_MAGIC);
	/* 4  the bitmap major for now, could change... */
	bsb->version = __cpu_to_le32(4); /* v4 is compatible with mdraid v1.x */
	/* 8  128 bit uuid - must match md device uuid */
	memcpy(bsb->uuid, sb->set_uuid, sizeof(bsb->uuid));
	/* 24  event counter for the bitmap (1) */
	bsb->events = 0;
	/* 32  event counter when last bit cleared (2) */
	bsb->events_cleared = 0;
	/* 40  the size of the md device's sync range(3) */
	bsb->sync_size = sb->data_size;
	/* 48  bitmap state information */
	bsb->state = 0;
	/* 52  the bitmap chunk size in bytes, 64MB is default on linux */
	bsb->chunksize = __cpu_to_le32(64 * 1024 * 1024);
	/* 5 is considered safe default. 56  seconds between disk flushes */
	bsb->daemon_sleep = __cpu_to_le32(5);
	/* 60  number of outstanding write-behind writes */
	bsb->write_behind = 0;
	/* 64 number of 512-byte sectors that are reserved for the bitmap. */
	bsb->sectors_reserved = __cpu_to_le32(roundup(__le64_to_cpu(bsb->sync_size) / __le32_to_cpu(bsb->chunksize), 8));
	/* 68 the maximum number of nodes in cluster. */
	bsb->nodes = 0;
	/* 72 cluster name to which this md belongs */
	//bsb->cluster_name[64];
	/* set to zero */
	// pad[256 - 136];

	/* Increase bitmap chunk size till we fit in sectors max */
	while (__le32_to_cpu(bsb->sectors_reserved) > BITMAP_SECTORS_MAX) {
		bsb->chunksize = __cpu_to_le32(__le32_to_cpu(bsb->chunksize) * 2);
		bsb->sectors_reserved = __cpu_to_le32(roundup(__le64_to_cpu(bsb->sync_size) / __le32_to_cpu(bsb->chunksize), 8));
	}

	return 0;
}

static int mdraid_generate(struct image *image)
{
	mdraid_img_t *md = image->handler_priv;
	struct mdp_superblock_1 *sb = md->sb;
	bitmap_super_t *bsb = &md->bsb;

	/* Construct image file */
	int ret;
	ret = prepare_image(image, image->size);
	if (ret)
		return ret;
	/* Write superblock */
	ret = insert_data(image, sb, imageoutfile(image), md->superblock_size, __le64_to_cpu(sb->super_offset) * 512);
	if (ret)
		return ret;
	/* Write bitmap */
	if (__le32_to_cpu(sb->feature_map) & MD_FEATURE_BITMAP_OFFSET) {
		/* bitmap_offset is signed, the bitmap can be located before the superblock */
		__s64 bitmap_sector = (__s64)__le64_to_cpu(sb->super_offset) +
				      (__s32)__le32_to_cpu(sb->bitmap_offset);

		ret = insert_data(image, bsb, imageoutfile(image), sizeof(*bsb),
				  (unsigned long long)bitmap_sector * 512);
		if (ret)
			return ret;
	}
	/* Write data */
	if (md->img_data) {
		ret = insert_image(image, md->img_data, md->img_data->size,
				   md->data_offset * 512, 0, 0, cfg_true);
		if (ret)
			return ret;
	}

	return 0;
}

static cfg_opt_t mdraid_opts[] = {
	CFG_STR("label", "any:42", CFGF_NONE),
	CFG_INT("level", 1, CFGF_NONE),
	CFG_INT("devices", 1, CFGF_NONE),
	CFG_INT("role", -1, CFGF_NONE),
	CFG_INT("timestamp", -1, CFGF_NONE),
	CFG_STR("raid-uuid", NULL, CFGF_NONE),
	CFG_STR("disk-uuid", NULL, CFGF_NONE),
	CFG_STR("image", NULL, CFGF_NONE),
	CFG_STR("parent", NULL, CFGF_NONE),
	CFG_STR("metadata", "1.2", CFGF_NONE),
	CFG_END()
};

struct image_handler mdraid_handler = {
	.type = "mdraid",
	.no_rootpath = cfg_true,
	.parse = mdraid_parse,
	.setup = mdraid_setup,
	.generate = mdraid_generate,
	.opts = mdraid_opts,
};
