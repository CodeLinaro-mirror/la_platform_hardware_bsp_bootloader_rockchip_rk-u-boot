/*
 * Copyright (C) 2017 The Android Open Source Project
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use, copy,
 * modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <common.h>
#include <image.h>
#include <android_image.h>
#include <malloc.h>
#include <mapmem.h>
#include <errno.h>
#include <command.h>
#include <mmc.h>
#include <blk.h>
#include <part.h>
#include <android_avb/avb_ops_user.h>
#include <android_avb/libavb_ab.h>
#include <android_avb/avb_atx_validate.h>
#include <android_avb/avb_atx_types.h>
#include <optee_include/OpteeClientInterface.h>
#include <optee_include/tee_api_defines.h>
#include <android_avb/avb_vbmeta_image.h>
#include <android_avb/avb_atx_validate.h>

static void byte_to_block(int64_t *offset,
			  size_t *num_bytes,
			  lbaint_t *offset_blk,
			  lbaint_t *blkcnt)
{
	*offset_blk = (lbaint_t)(*offset / 512);
	if (*num_bytes % 512 == 0) {
		if (*offset % 512 == 0) {
			*blkcnt = (lbaint_t)(*num_bytes / 512);
		} else {
			*blkcnt = (lbaint_t)(*num_bytes / 512) + 1;
		}
	} else {
		if (*offset % 512 == 0) {
			*blkcnt = (lbaint_t)(*num_bytes / 512) + 1;
		} else {
			if ((*offset % 512) + (*num_bytes % 512) < 512 ||
			    (*offset % 512) + (*num_bytes % 512) == 512) {
				*blkcnt = (lbaint_t)(*num_bytes / 512) + 1;
			} else {
				*blkcnt = (lbaint_t)(*num_bytes / 512) + 2;
			}
		}
	}
}

static AvbIOResult read_from_partition(AvbOps* ops,
                                       const char* partition,
                                       int64_t offset,
                                       size_t num_bytes,
                                       void* buffer,
                                       size_t* out_num_read)
{
	char *dev_iface = "mmc";
	int dev_num = 0;
	struct blk_desc *dev_desc;
	lbaint_t offset_blk, blkcnt;
	disk_partition_t part_info;

	byte_to_block(&offset, &num_bytes, &offset_blk, &blkcnt);
	dev_desc = blk_get_dev(dev_iface, dev_num);
	if (!dev_desc) {
		printf("Could not find %s %d\n", dev_iface, dev_num);
		return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
	}

	if (part_get_info_by_name(dev_desc, partition, &part_info) < 0) {
		printf("Could not find \"%s\" partition\n", partition);
		return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
	}

	if((offset % 512 == 0) && (num_bytes % 512 == 0)) {
		blk_dread(dev_desc, part_info.start + offset_blk, blkcnt, buffer);
		*out_num_read = blkcnt * 512;
	} else {
		char *buffer_temp;
		buffer_temp = malloc(512 * blkcnt);
		if (buffer_temp == NULL) {
			printf("malloc error!\n");
			return AVB_IO_RESULT_ERROR_OOM;
		}
		blk_dread(dev_desc, part_info.start + offset_blk, blkcnt, buffer_temp);
		memcpy(buffer, buffer_temp + (offset % 512), num_bytes);
		*out_num_read = num_bytes;
		free(buffer_temp);
	}

	return AVB_IO_RESULT_OK;
}

static AvbIOResult write_to_partition(AvbOps* ops,
                                      const char* partition,
                                      int64_t offset,
                                      size_t num_bytes,
                                      const void* buffer)
{
	const char *dev_iface = "mmc";
	int dev_num = 0;
	struct blk_desc *dev_desc;
	char *buffer_temp;
	disk_partition_t part_info;
	lbaint_t offset_blk, blkcnt;

	byte_to_block(&offset, &num_bytes, &offset_blk, &blkcnt);
	buffer_temp = malloc(512 * blkcnt);
	if (buffer_temp == NULL) {
		printf("malloc error!\n");
		return AVB_IO_RESULT_ERROR_OOM;
	}
	memset(buffer_temp, 0, 512 * blkcnt);
	dev_desc = blk_get_dev(dev_iface, dev_num);
	if (!dev_desc) {
		printf("Could not find %s %d\n", dev_iface, dev_num);
		return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
	}

	if (part_get_info_by_name(dev_desc, partition, &part_info) < 0) {
		printf("Could not find \"%s\" partition\n", partition);
		return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
	}

	if ((offset % 512 != 0) && (num_bytes % 512) != 0) {
		blk_dread(dev_desc, part_info.start + offset_blk, blkcnt, buffer_temp);
	}

	memcpy(buffer_temp, buffer + (offset % 512), num_bytes);
	blk_dwrite(dev_desc, part_info.start + offset_blk, blkcnt, buffer);
	free(buffer_temp);

	return AVB_IO_RESULT_OK;
}

static AvbIOResult validate_vbmeta_public_key(
	AvbOps *ops,
	const uint8_t *public_key_data,
	size_t public_key_length,
	const uint8_t *public_key_metadata,
	size_t public_key_metadata_length,
	bool *out_is_trusted)
{
#ifdef AVB_VBMETA_PUBLIC_KEY_VALIDATE
	if (out_is_trusted != NULL) {
		avb_atx_validate_vbmeta_public_key(ops,
						   public_key_data,
						   public_key_length,
						   public_key_metadata,
						   public_key_metadata_length,
						   out_is_trusted);
	}
#else
	if (out_is_trusted != NULL) {
		*out_is_trusted = true;
	}
#endif
	return AVB_IO_RESULT_OK;
}

static AvbIOResult read_rollback_index(AvbOps *ops,
                                       size_t rollback_index_location,
                                       uint64_t *out_rollback_index)
{
	if (out_rollback_index != NULL) {
#ifdef CONFIG_OPTEE_CLIENT
		int ret;
		ret = trusty_read_rollback_index(rollback_index_location,
						 out_rollback_index);
		if (ret == TEE_ERROR_GENERIC) {
			*out_rollback_index = 0;
			ret = trusty_write_rollback_index(rollback_index_location,
							  *out_rollback_index);
			if (ret != 0) {
				printf("%s: init rollback index error\n", __FILE__);
				return AVB_IO_RESULT_ERROR_IO;
			}
			ret = trusty_read_rollback_index(rollback_index_location,
							 out_rollback_index);
			if (ret == 0)
				return AVB_IO_RESULT_OK;
		} else if (ret == 0) {
			return AVB_IO_RESULT_OK;
		} else {
			printf("trusty_read_rollback_index ret = %x\n", ret);
			return AVB_IO_RESULT_ERROR_IO;
		}
#endif
	}
	return AVB_IO_RESULT_ERROR_IO;
}

static AvbIOResult write_rollback_index(AvbOps *ops,
                                        size_t rollback_index_location,
                                        uint64_t rollback_index)
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_write_rollback_index(rollback_index_location, rollback_index)) {
		printf("%s: Fail to write rollback index\n", __FILE__);
		return AVB_IO_RESULT_ERROR_IO;
	}
	return AVB_IO_RESULT_OK;
#endif
	return AVB_IO_RESULT_ERROR_IO;
}

static AvbIOResult read_is_device_unlocked(AvbOps *ops, bool *out_is_unlocked)
{
	if (out_is_unlocked != NULL) {
#ifdef CONFIG_OPTEE_CLIENT
		int ret;

		ret = trusty_read_lock_state((uint8_t *)out_is_unlocked);
		if (ret == TEE_ERROR_GENERIC) {
			*out_is_unlocked = 1;
			if (trusty_write_lock_state(*out_is_unlocked)) {
				printf("%s: init lock state error\n", __FILE__);
				return AVB_IO_RESULT_ERROR_IO;
			}

			ret = trusty_read_lock_state((uint8_t *)out_is_unlocked);
			if(ret == 0)
				return 0;
		} else if (ret == 0) {
			return AVB_IO_RESULT_OK;
		} else {
			printf("read_is_device_unlocked ret = %x\n", ret);
			return AVB_IO_RESULT_ERROR_IO;
		}
#endif
	}
	return AVB_IO_RESULT_ERROR_IO;
}

static AvbIOResult write_is_device_unlocked(AvbOps *ops, bool *out_is_unlocked)
{
	if (out_is_unlocked != NULL) {
#ifdef CONFIG_OPTEE_CLIENT
		if (trusty_write_lock_state(*out_is_unlocked)) {
			printf("%s: Fail to write lock state\n", __FILE__);
			return AVB_IO_RESULT_ERROR_IO;
		}
		return AVB_IO_RESULT_OK;
#endif
	}
	return AVB_IO_RESULT_ERROR_IO;
}

static AvbIOResult get_size_of_partition(AvbOps *ops,
                                         const char *partition,
                                         uint64_t *out_size_in_bytes)
{
	const char *dev_iface = "mmc";
	int dev_num = 0;
	struct blk_desc *dev_desc;
	disk_partition_t part_info;

	dev_desc = blk_get_dev(dev_iface, dev_num);
	if (!dev_desc) {
		printf("Could not find %s %d\n", dev_iface, dev_num);
		return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
	}

	if (part_get_info_by_name(dev_desc, partition, &part_info) < 0) {
		printf("Could not find \"%s\" partition\n", partition);
		return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
	}
	*out_size_in_bytes = (part_info.size) * 512;
	return AVB_IO_RESULT_OK;
}

static AvbIOResult get_unique_guid_for_partition(AvbOps *ops,
                                                 const char *partition,
                                                 char *guid_buf,
                                                 size_t guid_buf_size)
{
	const char *dev_iface = "mmc";
	int dev_num = 0;
	struct blk_desc *dev_desc;
	disk_partition_t part_info;
	dev_desc = blk_get_dev(dev_iface, dev_num);
	if (!dev_desc) {
		printf("Could not find %s %d\n", dev_iface, dev_num);
		return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
	}

	if (part_get_info_by_name(dev_desc, partition, &part_info) < 0) {
		printf("Could not find \"%s\" partition\n", partition);
		return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
	}
	if (guid_buf != NULL && guid_buf_size > 0) {
		memcpy(guid_buf, part_info.uuid, guid_buf_size);
	}
	return AVB_IO_RESULT_OK;
}

/* read permanent attributes from rpmb */
AvbIOResult avb_read_perm_attr(AvbAtxOps* atx_ops,
			       AvbAtxPermanentAttributes* attributes)
{
	if (attributes != NULL) {
#ifdef CONFIG_OPTEE_CLIENT
		trusty_read_permanent_attributes((uint8_t *)attributes,
						 sizeof(struct AvbAtxPermanentAttributes));
		return AVB_IO_RESULT_OK;
#endif
	}

	return -1;
}

/*read permanent attributes hash from efuse */
AvbIOResult avb_read_perm_attr_hash(AvbAtxOps* atx_ops,
				    uint8_t hash[AVB_SHA256_DIGEST_SIZE])
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_read_attribute_hash((uint32_t *)hash, AVB_SHA256_DIGEST_SIZE / 4))
		return -1;
#else
	avb_error("Please open the macro!\n");
	return -1;
#endif
	return AVB_IO_RESULT_OK;
}

AvbOps* avb_ops_user_new(void) {
  AvbOps* ops;

  ops = calloc(1, sizeof(AvbOps));
  if (ops == NULL) {
    avb_error("Error allocating memory for AvbOps.\n");
    goto out;
  }

  ops->ab_ops = calloc(1, sizeof(AvbABOps));
  if (ops->ab_ops == NULL) {
    avb_error("Error allocating memory for AvbABOps.\n");
    free(ops);
    goto out;
  }

  ops->atx_ops = calloc(1, sizeof(AvbAtxOps));
  if (ops->atx_ops == NULL) {
    avb_error("Error allocating memory for AvbAtxOps.\n");
    free(ops->ab_ops);
    free(ops);
    goto out;
  }
  ops->ab_ops->ops = ops;
  ops->atx_ops->ops = ops;

  ops->read_from_partition = read_from_partition;
  ops->write_to_partition = write_to_partition;
  ops->validate_vbmeta_public_key = validate_vbmeta_public_key;
  ops->read_rollback_index = read_rollback_index;
  ops->write_rollback_index = write_rollback_index;
  ops->read_is_device_unlocked = read_is_device_unlocked;
  ops->write_is_device_unlocked = write_is_device_unlocked;
  ops->get_unique_guid_for_partition = get_unique_guid_for_partition;
  ops->get_size_of_partition = get_size_of_partition;
  ops->ab_ops->read_ab_metadata = avb_ab_data_read;
  ops->ab_ops->write_ab_metadata = avb_ab_data_write;
  ops->atx_ops->read_permanent_attributes = avb_read_perm_attr;
  ops->atx_ops->read_permanent_attributes_hash = avb_read_perm_attr_hash;

out:
  return ops;
}


void avb_ops_user_free(AvbOps* ops) {
  free(ops->ab_ops);
  free(ops->atx_ops);
  free(ops);
}

/* rk used */
int avb_read_slot_count(char *slot_count)
{
	*slot_count = CURR_SLOT_NUM;
	return 0;
}

int avb_read_slot_suffixes(char *slot_suffixes)
{
	memcpy(slot_suffixes, CURR_SYSTEM_SLOT_SUFFIX,
	       strlen(CURR_SYSTEM_SLOT_SUFFIX));
	return 0;
}

int avb_set_slot_active(unsigned int *slot_number)
{
	AvbOps* ops;
	ops = avb_ops_user_new();
	if (ops == NULL) {
		printf("avb_ops_user_new() failed!\n");
		return -1;
	}
	printf("set_slot_active\n");
	if (avb_ab_mark_slot_active(ops->ab_ops, *slot_number) != 0) {
		printf("set_slot_active error!\n");
		avb_ops_user_free(ops);
		return -1;
	}

	avb_ops_user_free(ops);
	return 0;
}

int avb_get_current_slot(char *select_slot)
{
	AvbOps* ops;
	ops = avb_ops_user_new();
	if (ops == NULL) {
		printf("avb_ops_user_new() failed!\n");
		return -1;
	}
	if (avb_ab_slot_select(ops->ab_ops, select_slot) != 0) {
		printf("get_current_slot error!\n");
		avb_ops_user_free(ops);
		return -1;
	}

	avb_ops_user_free(ops);
	return 0;
}

int avb_read_permanent_attributes(uint8_t *attributes, uint32_t size)
{
#ifdef CONFIG_OPTEE_CLIENT
	if(trusty_read_permanent_attributes(attributes, size) != 0) {
		return -1;
	}

	return 0;
#endif
	return -1;
}

int avb_write_permanent_attributes(uint8_t *attributes, uint32_t size)
{
#ifdef CONFIG_OPTEE_CLIENT
	if(trusty_write_permanent_attributes(attributes, size) != 0) {
		return -1;
	}
	return 0;
#endif
	return -1;
}

int avb_read_flash_lock_state(uint8_t *flash_lock_state)
{
#ifdef CONFIG_OPTEE_CLIENT
	int ret;

	ret = trusty_read_flash_lock_state(flash_lock_state);
	if (ret == TEE_ERROR_GENERIC) {
		*flash_lock_state = 1;
		if (trusty_write_flash_lock_state(*flash_lock_state))
			return -1;
		ret = trusty_read_flash_lock_state(flash_lock_state);
		if (ret == 0)
			return 0;
	} else if (ret == 0) {
		return 0;
	} else {
		printf("avb_read_flash_lock_state ret = %x\n", ret);
		return -1;
	}
#endif
	return -1;
}

int avb_write_flash_lock_state(uint8_t flash_lock_state)
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_write_flash_lock_state(flash_lock_state))
		return -1;
	return 0;
#endif
	return -1;
}

int avb_read_lock_state(uint8_t *lock_state)
{
#ifdef CONFIG_OPTEE_CLIENT
	int ret;

	ret = trusty_read_lock_state(lock_state);
	if (ret == TEE_ERROR_GENERIC) {
		*lock_state = 1;
		if (avb_write_lock_state(*lock_state))
			return -1;
		ret = trusty_read_lock_state(lock_state);
		if (ret == 0)
			return 0;
	} else if (ret == 0) {
		return 0;
	} else {
		printf("avb_read_lock_state ret = %x\n", ret);
		return -1;
	}
#endif
	return -1;
}

int avb_write_lock_state(uint8_t lock_state)
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_write_lock_state(lock_state))
		return -1;
	return 0;
#endif
	return -1;
}

int avb_read_perm_attr_flag(uint8_t *flag)
{
#ifdef CONFIG_OPTEE_CLIENT
	int ret;

	ret = trusty_read_permanent_attributes_flag(flag);
	if (ret == TEE_ERROR_GENERIC) {
		*flag = 0;
		if (avb_write_perm_attr_flag(*flag))
			return -1;
		ret = trusty_read_permanent_attributes_flag(flag);
		if (ret == 0)
			return 0;
	} else if (ret == 0) {
		return 0;
	} else {
		printf("avb_read_perm_attr_flag ret = %x\n", ret);
		return -1;
	}
#endif
	return -1;
}

int avb_write_perm_attr_flag(uint8_t flag)
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_write_permanent_attributes_flag(flag))
		return -1;
	return 0;
#endif
	return -1;
}

int avb_read_vbootkey_hash(uint8_t *buf, uint8_t length)
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_read_vbootkey_hash((uint32_t *)buf,
				      (uint32_t)length / sizeof(uint32_t)))
		return -1;
	return 0;
#endif
	return -1;
}

int avb_write_vbootkey_hash(uint8_t *buf, uint8_t length)
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_write_vbootkey_hash((uint32_t *)buf,
				       (uint32_t)length / sizeof(uint32_t)))
		return -1;
	return 0;
#endif
	return -1;
}

int avb_close_optee_client(void)
{
#ifdef CONFIG_OPTEE_CLIENT
	if(trusty_notify_optee_uboot_end())
		return -1;
	return 0;
#endif
	return -1;
}

int avb_write_attribute_hash(uint8_t *buf, uint8_t length)
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_write_attribute_hash((uint32_t *)buf,
	    (uint32_t)(length/sizeof(uint32_t))))
		return -1;
	return 0;
#endif
	return -1;
}

#define VBMETA_MAX_SIZE 65536
#define ROLLBACK_MAX_SIZE 20

int avb_read_all_rollback_index(char *buffer)
{
	AvbOps* ops;
	AvbVBMetaImageHeader vbmeta_header;
	uint8_t* vbmeta_buf = NULL;
	uint64_t stored_rollback_index;
	AvbIOResult io_ret;
	size_t vbmeta_num_read;
	char temp[ROLLBACK_MAX_SIZE] = {0};
	AvbAtxPublicKeyMetadata *metadata;

	vbmeta_buf = malloc(VBMETA_MAX_SIZE);
	if (vbmeta_buf == NULL) {
		return -1;
	}

	ops = avb_ops_user_new();
	if (ops == NULL) {
		free(vbmeta_buf);
		printf("avb_ops_user_new() failed!\n");
		return -1;
	}

	io_ret = ops->read_rollback_index(
		ops, 0, &stored_rollback_index);
	if (io_ret != AVB_IO_RESULT_OK)
		goto out;

	io_ret = ops->read_from_partition(ops,
					  "vbmeta_a",
					  0,
					  VBMETA_MAX_SIZE,
					  vbmeta_buf,
					  &vbmeta_num_read);
	if (io_ret != AVB_IO_RESULT_OK)
		goto out;

	if (vbmeta_num_read != VBMETA_MAX_SIZE)
		goto out;
	sprintf(temp, "%lld", stored_rollback_index);
	strncat(buffer, temp, ROLLBACK_MAX_SIZE);
	strncat(buffer, ":", 1);
	avb_vbmeta_image_header_to_host_byte_order((AvbVBMetaImageHeader*)
						   vbmeta_buf,
                                                   &vbmeta_header);
	sprintf(temp, "%lld", vbmeta_header.rollback_index);
	strncat(buffer, temp, ROLLBACK_MAX_SIZE);
	strncat(buffer, ",", 1);
	if (vbmeta_header.public_key_metadata_size > 0) {
		metadata = (AvbAtxPublicKeyMetadata *)(vbmeta_buf +
			   sizeof(AvbVBMetaImageHeader) +
			   vbmeta_header.authentication_data_block_size +
			   vbmeta_header.public_key_metadata_offset);
		/* Verify the PIK certificate. */
		io_ret =
			ops->read_rollback_index(ops,
						AVB_ATX_PIK_VERSION_LOCATION,
						&stored_rollback_index);
		if (io_ret != AVB_IO_RESULT_OK) {
			avb_error("Failed to read PIK minimum version.\n");
			goto out;
		}
		/* PIK rollback index */
		sprintf(temp, "%lld", stored_rollback_index);
		strncat(buffer, temp, ROLLBACK_MAX_SIZE);
		strncat(buffer, ":", 1);
		sprintf(temp, "%lld", metadata->\
			product_intermediate_key_certificate.\
			signed_data.key_version);
		strncat(buffer, temp, ROLLBACK_MAX_SIZE);
		strncat(buffer, ",", 1);
		/* Verify the PSK certificate. */
		io_ret =
			ops->read_rollback_index(ops,
						 AVB_ATX_PSK_VERSION_LOCATION,
						 &stored_rollback_index);
		if (io_ret != AVB_IO_RESULT_OK) {
			avb_error("Failed to read PSK minimum version.\n");
			goto out;
		}
		/* PSK rollback index */
		sprintf(temp, "%lld", stored_rollback_index);
		strncat(buffer, temp, ROLLBACK_MAX_SIZE);
		strncat(buffer, ":", 1);
		sprintf(temp, "%lld", metadata->\
			product_signing_key_certificate.\
			signed_data.key_version);
		strncat(buffer, temp, ROLLBACK_MAX_SIZE);
		strncat(buffer, ",", 1);
	}

	io_ret = ops->read_from_partition(ops,
					  "vbmeta_b",
					  0,
					  VBMETA_MAX_SIZE,
					  vbmeta_buf,
					  &vbmeta_num_read);
	if (io_ret != AVB_IO_RESULT_OK)
		goto out;

	if (vbmeta_num_read != VBMETA_MAX_SIZE)
		goto out;

	sprintf(temp, "%lld", stored_rollback_index);
	strncat(buffer, temp, ROLLBACK_MAX_SIZE);
	strncat(buffer, ":", 1);
	avb_vbmeta_image_header_to_host_byte_order((AvbVBMetaImageHeader*)
						   vbmeta_buf,
                                                   &vbmeta_header);
	sprintf(temp, "%lld", vbmeta_header.rollback_index);
	strncat(buffer, temp, ROLLBACK_MAX_SIZE);
	if (vbmeta_header.public_key_metadata_size > 0) {
		metadata = (AvbAtxPublicKeyMetadata *)(vbmeta_buf +
			   sizeof(AvbVBMetaImageHeader) +
			   vbmeta_header.authentication_data_block_size +
			   vbmeta_header.public_key_metadata_offset);
		/* Verify the PIK certificate. */
		io_ret =
			ops->read_rollback_index(ops,
						 AVB_ATX_PIK_VERSION_LOCATION,
						 &stored_rollback_index);
		if (io_ret != AVB_IO_RESULT_OK) {
			avb_error("Failed to read PIK minimum version.\n");
			goto out;
		}
		/* PIK rollback index */
		strncat(buffer, ",", 1);
		sprintf(temp, "%lld", stored_rollback_index);
		strncat(buffer, temp, ROLLBACK_MAX_SIZE);
		strncat(buffer, ":", 1);
		sprintf(temp, "%lld", metadata->\
			product_intermediate_key_certificate.\
			signed_data.key_version);
		strncat(buffer, temp, ROLLBACK_MAX_SIZE);
		strncat(buffer, ",", 1);
		/* Verify the PSK certificate. */
		io_ret =
			ops->read_rollback_index(ops,
						 AVB_ATX_PSK_VERSION_LOCATION,
						 &stored_rollback_index);
		if (io_ret != AVB_IO_RESULT_OK) {
			avb_error("Failed to read PSK minimum version.\n");
			goto out;
		}
		/* PSK rollback index */
		sprintf(temp, "%lld", stored_rollback_index);
		strncat(buffer, temp, ROLLBACK_MAX_SIZE);
		strncat(buffer, ":", 1);
		sprintf(temp, "%lld", metadata->\
			product_signing_key_certificate.\
			signed_data.key_version);
		strncat(buffer, temp, ROLLBACK_MAX_SIZE);
	}

	avb_ops_user_free(ops);
	free(vbmeta_buf);

	return 0;
out:
	avb_ops_user_free(ops);
	free(vbmeta_buf);

	return -1;
}

int avb_read_bootloader_locked_flag(uint8_t *flag)
{
#ifdef CONFIG_OPTEE_CLIENT
	if (trusty_read_vbootkey_enable_flag(flag)) {
		return -1;
	}
	return 0;
#endif
	return -1;
}

void avb_get_at_vboot_state(char *buf)
{
	char temp_buffer[30] = {0};
	char temp_flag = 0;
	char temp_data[3] = {0, 0, 0};
	char crlf[3] = {'\r', '\n', 0};
	char *lock_state = "bootloader-locked=";
	char *btld_min_ver = "bootloader-min-versions=";
	char *avb_perm_attr_set = "avb-perm-attr-set=";
	char *avb_lock = "avb-locked=";
	char *avb_unlock_dis = "avb-unlock-disabled=";
	char *avb_min_ver = "avb-min-versions=";

	if (avb_read_perm_attr_flag((uint8_t *)&temp_flag)) {
		printf("Can not read perm_attr_flag!\n");
		strcat(buf, avb_perm_attr_set);
		strcat(buf, crlf);
	} else {
		temp_data[0] = temp_flag + 0x30;
		strcat(buf, avb_perm_attr_set);
		strcat(buf, temp_data);
		strcat(buf, crlf);
	}

	if (avb_read_lock_state((uint8_t *)&temp_flag)) {
		printf("Can not read lock state!\n");
		strcat(buf, avb_lock);
		strcat(buf, crlf);
		strcat(buf, avb_unlock_dis);
		strcat(buf, crlf);
	} else {
		temp_data[0] = (temp_flag & 0x1) + 0x30;
		strcat(buf, avb_lock);
		strcat(buf, temp_data);
		strcat(buf, crlf);
		temp_data[0] = ((temp_flag >> 1) & 0x1) + 0x30;
		strcat(buf, avb_unlock_dis);
		strcat(buf, temp_data);
		strcat(buf, crlf);
	}

	if (avb_read_bootloader_locked_flag((uint8_t *)&temp_flag)) {
		printf("Can not read bootloader locked flag!\n");
		strcat(buf, lock_state);
		strcat(buf, crlf);
	} else {
		temp_data[0] = temp_flag + 0x30;
		strcat(buf, lock_state);
		strcat(buf, temp_data);
		strcat(buf, crlf);
	}

	if (!avb_read_all_rollback_index(temp_buffer)) {
		strcat(buf, avb_min_ver);
		strcat(buf, temp_buffer);
		strcat(buf, crlf);
	} else {
		strcat(buf, avb_min_ver);
		strcat(buf, crlf);
	}
	/* miniloader is not ready, bootloader-min-versions=-1 */
	sprintf(temp_data,"%d",-1);
	strcat(buf, btld_min_ver);
	strcat(buf, temp_data);
	strcat(buf, crlf);
}

int avb_get_ab_info(AvbABData* ab_data)
{
	AvbOps* ops;
	AvbIOResult io_ret = 0;

	ops = avb_ops_user_new();
	if (ops == NULL) {
		printf("%s: avb_ops_user_new() failed!\n", __FILE__);
		return -1;
	}

	io_ret = ops->ab_ops->read_ab_metadata(ops->ab_ops, ab_data);
	if (io_ret != AVB_IO_RESULT_OK) {
		avb_error("I/O error while loading A/B metadata.\n");
		avb_ops_user_free(ops);
		return -1;
	}

	avb_ops_user_free(ops);
	return 0;
}

int avb_get_part_has_slot_info(const char *base_name)
{
       char *part_name;
       int part_num;
       size_t part_name_len;
       disk_partition_t part_info;
       const char *dev_iface = "mmc";
       struct blk_desc *dev_desc;
       int dev_num = 0;
       const char *slot_suffix = "_a";

       dev_desc = blk_get_dev(dev_iface, dev_num);
       if (!dev_desc) {
               printf("Could not find %s %d\n", dev_iface, dev_num);
               return -1;
       }

       part_name_len = strlen(base_name) + 1;
       if (slot_suffix)
               part_name_len += strlen(slot_suffix);
       part_name = malloc(part_name_len);
       if (!part_name)
               return -1;
       strcpy(part_name, base_name);
       if (slot_suffix)
               strcat(part_name, slot_suffix);

       part_num = part_get_info_by_name(dev_desc, part_name, &part_info);
       if (part_num < 0) {
               debug("Could not find partition \"%s\"\n", part_name);
               part_num = -1;
       }

       free(part_name);
       return part_num;
}

static bool slot_is_bootable(AvbABSlotData* slot) {
  return slot->priority > 0 &&
         (slot->successful_boot || (slot->tries_remaining > 0));
}

AvbABFlowResult avb_ab_slot_select(AvbABOps* ab_ops,char select_slot[])
{
	AvbABFlowResult ret = 0;
	AvbIOResult io_ret = 0;
	AvbABData ab_data;
	size_t slot_index_to_boot;

	io_ret = ab_ops->read_ab_metadata(ab_ops, &ab_data);
	if (io_ret != AVB_IO_RESULT_OK) {
		avb_error("I/O error while loading A/B metadata.\n");
		return io_ret;
	}
	if (slot_is_bootable(&ab_data.slots[0]) && slot_is_bootable(&ab_data.slots[1])) {
		if (ab_data.slots[1].priority > ab_data.slots[0].priority) {
			slot_index_to_boot = 1;
		} else {
			slot_index_to_boot = 0;
		}
	} else if(slot_is_bootable(&ab_data.slots[0])) {
		slot_index_to_boot = 0;
	} else if(slot_is_bootable(&ab_data.slots[1])) {
		slot_index_to_boot = 1;
	} else {
		avb_error("No bootable slots found.\n");
		ret = AVB_AB_FLOW_RESULT_ERROR_NO_BOOTABLE_SLOTS;
		goto out;
	}
	if (slot_index_to_boot == 0) {
		select_slot[0] = '_';
		select_slot[1] = 'a';
		select_slot[2] = '\0';
	} else if(slot_index_to_boot == 1) {
		select_slot[0] = '_';
		select_slot[1] = 'b';
		select_slot[2] = '\0';
	}
out:
	return ret;
}
