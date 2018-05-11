/*
 * Copyright (C) 2016 The Android Open Source Project
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <android_bootloader.h>
#include <android_avb/avb_version.h>
#include <android_avb/avb_ab_flow.h>
#include <android_avb/avb_ops_user.h>
#include <android_cmds.h>
#include <malloc.h>
#include <common.h>
#include <bootm.h>
#include <command.h>
#include <android_bootloader_message.h>
#include <android_avb/rk_avb_ops_user.h>

static int do_boot_android(cmd_tbl_t *cmdtp, int flag, int argc,
			   char * const argv[])
{
	unsigned long load_address;
	int ret = CMD_RET_SUCCESS;
	char *addr_arg_endp, *addr_str;
	struct blk_desc *dev_desc;
	disk_partition_t part_info;

	if (argc < 4)
		return CMD_RET_USAGE;
	if (argc > 5)
		return CMD_RET_USAGE;

	if (argc >= 5) {
		load_address = simple_strtoul(argv[4], &addr_arg_endp, 16);
		if (addr_arg_endp == argv[4] || *addr_arg_endp != '\0')
			return CMD_RET_USAGE;
	} else {
		addr_str = env_get("loadaddr");
		if (addr_str)
			load_address = simple_strtoul(addr_str, NULL, 16);
		else
			load_address = CONFIG_SYS_LOAD_ADDR;
	}

	if (part_get_info_by_dev_and_name_or_num(argv[1], argv[2],
						 &dev_desc, &part_info) < 0) {
		return CMD_RET_FAILURE;
	}

	ret = android_bootloader_boot_flow(dev_desc, &part_info, argv[3],
					   load_address);
	if (ret < 0) {
		printf("Android boot failed, error %d.\n", ret);
		return CMD_RET_FAILURE;
	}
	return CMD_RET_SUCCESS;
}

U_BOOT_CMD(
	boot_android, 5, 0, do_boot_android,
	"Execute the Android Bootloader flow.",
	"<interface> <dev[:part|;part_name]> <slot> [<kernel_addr>]\n"
	"    - Load the Boot Control Block (BCB) from the partition 'part' on\n"
	"      device type 'interface' instance 'dev' to determine the boot\n"
	"      mode, and load and execute the appropriate kernel.\n"
	"      In normal and recovery mode, the kernel will be loaded from\n"
	"      the corresponding \"boot\" partition. In bootloader mode, the\n"
	"      command defined in the \"fastbootcmd\" variable will be\n"
	"      executed.\n"
	"      On Android devices with multiple slots, the pass 'slot' is\n"
	"      used to load the appropriate kernel. The standard slot names\n"
	"      are 'a' and 'b'.\n"
	"    - If 'part_name' is passed, preceded with a ; instead of :, the\n"
	"      partition name whose label is 'part_name' will be looked up in\n"
	"      the partition table. This is commonly the \"misc\" partition.\n"
);

#ifdef CONFIG_RK_AVB_LIBAVB_USER
static int bootloader_message_read(struct android_bootloader_message *data)
{
	AvbOps *ops;
	char requested_partitions[] = "misc";
	size_t out_num_read;
	char *buffer;

	ops = avb_ops_user_new();
	buffer = (char *)data;

	if (ops == NULL) {
		printf("avb_ops_user_new() failed!\n");
		return CMD_RET_FAILURE;
	}

	if (ops->read_from_partition(ops, requested_partitions,
				     0, 2048, buffer,
				     &out_num_read) != 0) {
		printf("do avb read error!\n");
		avb_ops_user_free(ops);
		return CMD_RET_FAILURE;
	}

	avb_ops_user_free(ops);

	return CMD_RET_SUCCESS;
}

static int bootloader_message_write(struct android_bootloader_message *data)
{
	AvbOps *ops;
	char requested_partitions[] = "misc";
	char *buffer;

	ops = avb_ops_user_new();
	buffer = (char *)data;

	if (ops == NULL) {
		printf("avb_ops_user_new() failed!\n");
		return CMD_RET_FAILURE;
	}

	if (ops->write_to_partition(ops, requested_partitions,
				     0, 2048, buffer) != 0) {
		printf("do avb write error!\n");
		avb_ops_user_free(ops);
		return CMD_RET_FAILURE;
	}

	avb_ops_user_free(ops);

	return CMD_RET_SUCCESS;
}

int do_avb_flow(cmd_tbl_t *cmdtp, int flag, int argc, char * const argv[])
{
	char slot_partition[2][20] = {{0}, {0}};
	unsigned long load_address;
	char *addr_str;
	AvbOps *ops;
	const char *avb_version;
	AvbSlotVerifyData *slot_data;
	AvbSlotVerifyFlags flags;
	const char *requested_partitions[] = {"boot", "system", NULL};
	char *command_line;
	uint8_t  unlocked;
	const char *mode_cmdline = NULL;
	char root_data[70] = "root=PARTUUID=";
	char *vboot_state = "androidboot.verifiedbootstate=";
	char avb_root_data[2000] = {0};
	size_t guid_buf_size = 37;
	char guid_buf[37];
	char verify_flag;
	char boot_slot_select[5];
	struct android_bootloader_message data;
	const char *fastboot_cmd = env_get("fastbootcmd");
	AvbABFlowResult ab_result;

	if (argc != 2)
		return CMD_RET_USAGE;

	bootloader_message_read(&data);
	if (!strcmp("bootonce-bootloader", data.command)) {
		memset(data.command, 0, sizeof(data.command));
		bootloader_message_write(&data);
		if (fastboot_cmd) {
			printf("bootonce-bootloader!\n");
			return run_command(fastboot_cmd, CMD_FLAG_ENV);
		} else {
			printf("The fastbootcmd is NULL!\n");
			goto fail;
		}
	} else if (!strcmp("boot-recovery", data.command)) {
		printf("Enter boot-recovery!\n");
	} else if(!strcmp("boot-normal", data.command)) {
		printf("Enter boot-normal!\n");
		mode_cmdline = "skip_initramfs";
	} else {
		/*
		 * Firstly, confirm if there is a command in misc partition in
		 * previous cases, and then we need to confirm whether user has
		 * requested to enter recovery mode by entering "reboot recovery"
		 * command through adb or serial console.
		 */
		char *env_rebootmode = env_get("reboot_mode");

		if (env_rebootmode && !strcmp("recovery", env_rebootmode))
			printf("Enter recovery mode by command 'reboot recovery'!\n");
		else
			mode_cmdline = "skip_initramfs";
	}

	avb_version = avb_version_string();
	printf("Android avb version is %s.\n", avb_version);
	ops = avb_ops_user_new();
	if (ops == NULL) {
		printf("avb_ops_user_new() failed!\n");
		goto fail;
	}

	if (ops->read_is_device_unlocked(ops, &unlocked) != AVB_IO_RESULT_OK) {
		printf("Error determining whether device is unlocked.\n");
		unlocked = ANDROID_VBOOT_UNLOCK;
		if (ops->write_is_device_unlocked(ops, &unlocked) != AVB_IO_RESULT_OK) {
			printf("Can not write lock state!\n");
			unlocked = ANDROID_VBOOT_LOCK;
		}
		if (ops->read_is_device_unlocked(ops, &unlocked) != AVB_IO_RESULT_OK) {
			printf("Can not read lock state!\n");
			unlocked = ANDROID_VBOOT_LOCK;
		}
	}

	printf("read_is_device_unlocked() ops returned that device is %s\n",
	       (unlocked & LOCK_MASK) ? "UNLOCKED" : "LOCKED");

	flags = AVB_SLOT_VERIFY_FLAGS_NONE;
	if (unlocked & LOCK_MASK)
		flags |= AVB_SLOT_VERIFY_FLAGS_ALLOW_VERIFICATION_ERROR;

	verify_flag = argv[1][0];
	if (verify_flag == 'v') {
		debug("start with verify!\n");
		ab_result =
		    avb_ab_flow(ops->ab_ops,
				requested_partitions,
				flags,
				AVB_HASHTREE_ERROR_MODE_RESTART_AND_INVALIDATE,
				&slot_data);
		if ((ab_result != AVB_AB_FLOW_RESULT_OK) &&
		    (ab_result !=
		    AVB_AB_FLOW_RESULT_OK_WITH_VERIFICATION_ERROR)) {
			printf("avb_ab_flow() error!\n");
			avb_ops_user_free(ops);
			goto fail;
		}

		if (ab_result ==\
		    AVB_AB_FLOW_RESULT_OK_WITH_VERIFICATION_ERROR) {
			strcat(avb_root_data, vboot_state);
			strcat(avb_root_data, "orange");
		} else if (ab_result == AVB_AB_FLOW_RESULT_OK) {
			strcat(avb_root_data, vboot_state);
			strcat(avb_root_data, "green");
		}

		command_line = android_assemble_cmdline(slot_data->ab_suffix,
							mode_cmdline);
		strcat(avb_root_data, " ");
		strcat(avb_root_data, command_line);
		strcat(avb_root_data, " ");
		strcat(avb_root_data, slot_data->cmdline);
		env_set("bootargs", avb_root_data);
		addr_str = env_get("kernel_addr_r");
		if (addr_str)
			load_address = simple_strtoul(addr_str, NULL, 16);
		else
			load_address = CONFIG_KERNEL_LOAD_ADDR;
		if (rk_avb_close_optee_client())
			printf("Can not close optee client!\n");

		memcpy((uint8_t*)load_address,
		       slot_data->loaded_partitions->data,
		       slot_data->loaded_partitions->data_size);
		android_bootloader_boot_kernel(load_address);
		avb_ops_user_free(ops);
	} else if (verify_flag == 'n') {
		load_address = CONFIG_SYS_LOAD_ADDR;
		rk_avb_ab_slot_select(ops->ab_ops, boot_slot_select);
		strcat(slot_partition[1], requested_partitions[1]);
		strcat(slot_partition[1], boot_slot_select);
		printf("%s\n", slot_partition[1]);
		ops->get_unique_guid_for_partition(ops,
						   slot_partition[1],
						   guid_buf,
						   guid_buf_size);
		strcat(root_data, guid_buf);
		command_line = android_assemble_cmdline(boot_slot_select,
							mode_cmdline);
		strcat(root_data, " ");
		strcat(root_data, command_line);
		env_set("bootargs", root_data);
		if (android_avb_boot_flow(boot_slot_select, load_address)) {
			printf("Cannot boot the system, goto the fastboot!\n");
			avb_ops_user_free(ops);
			goto fail;
		}
		avb_ops_user_free(ops);
	} else if (verify_flag == 'o') {
		load_address = CONFIG_SYS_LOAD_ADDR;
		strcat(slot_partition[1], requested_partitions[1]);
		ops->get_unique_guid_for_partition(ops,
						   slot_partition[1],
						   guid_buf,
						   guid_buf_size);
		strcat(root_data, guid_buf);
		command_line = android_assemble_cmdline(boot_slot_select,
							mode_cmdline);
		strcat(root_data, " ");
		strcat(root_data, command_line);
		env_set("bootargs", root_data);
		if (android_boot_flow(load_address)) {
			printf("Cannot boot the system, goto the fastboot!\n");
			avb_ops_user_free(ops);
			goto fail;
		}
		avb_ops_user_free(ops);
	} else {
		return CMD_RET_USAGE;
	}

	return CMD_RET_SUCCESS;
fail:
	if (fastboot_cmd == NULL) {
		printf("fastboot_cmd is null, run default fastboot_cmd!\n");
		fastboot_cmd = "usb start && fastboot usb 0";
	}

	return run_command(fastboot_cmd, CMD_FLAG_ENV);
}

static cmd_tbl_t cmd_avb[] = {
	U_BOOT_CMD_MKENT(flow, 2, 1, do_avb_flow, "", "")
};

static int do_boot_avb(cmd_tbl_t *cmdtp,
		       int flag,
		       int argc,
		       char * const argv[])
{
	cmd_tbl_t *cp;

	cp = find_cmd_tbl(argv[1], cmd_avb, ARRAY_SIZE(cmd_avb));

	argc--;
	argv++;

	if (cp == NULL || argc > cp->maxargs)
		return CMD_RET_USAGE;
	if (flag == CMD_FLAG_REPEAT && !cp->repeatable)
		return CMD_RET_SUCCESS;

	return cp->cmd(cmdtp, flag, argc, argv);
}

U_BOOT_CMD(
	bootavb, 29, 1, do_boot_avb,
	"Execute the Android avb a/b boot flow.",
	"flow v\n"
);
#endif
