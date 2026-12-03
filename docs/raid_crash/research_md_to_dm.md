# md 成员设备 包装成 dm 步骤

对于一个正在运行的 md 设备的成员设备，由于 md 会对其上独占锁（BLK_OPEN_EXCL），直接进行 dm 包装会返回 `-EBUSY`。

对于成员盘，我们的步骤是：
- 停止阵列；
- 把对应成员盘包装成 `dm-flakey`；
- 按照原超级块重新组装。

## 整体实现

```c
// 停止 /dev/md0
int md_fd = open("/dev/md0", O_RDWR);
ioctl(md_fd, STOP_ARRAY, 0);
close(md_fd);

// 用健康 dm-flakey 包住 /dev/ram0, 拿到健康态 dm0_dev
dm_ctl_fd = open("/dev/mapper/control", O_RDWR);
dev_t dm0_dev = dm_create_flakey("test-disk0", "/dev/ram0 0 600 0");

// 重新组装 /dev/md0 
int new_fd = open("/sys/module/md_mod/parameters/new_array", O_WRONLY);
write(new_fd, "md0", 3);
close(new_fd);


md_fd = open("/dev/md0", O_RDWR);
ioctl(md_fd, SET_ARRAY_INFO, NULL); 

// /dev/dm-0 /dev/md1 /dev/md2
dev_t members[3] = { dm0_dev, makedev(RAMDISK_MAJOR, 1), makedev(RAMDISK_MAJOR, 2) };
for (int i = 0; i < 3; i++) {
    mdu_disk_info_t d = {0};
    d.major = (int)major(members[i]);
    d.minor = (int)minor(members[i]);
    // state 留 0，让内核按盘上已有超级块识别角色
    ioctl(md_fd, ADD_NEW_DISK, &d);
}
mdu_param_t param = {0};
ioctl(md_fd, RUN_ARRAY, &param);

dm_reload_flakey("test-disk0", "/dev/ram0 0 0 600 1 error_reads");
```

## 创建 `dm-flakey` 

```c
static dev_t dm_create_flakey(const char* name, const char* params)
{
	size_t buf_size = 4096;
	struct dm_ioctl* dm = (struct dm_ioctl*)malloc(buf_size);

    if(!dm)
        fail("malloc buffer");

	// 创建 DM 设备
	init_dm_ioctl(dm, buf_size, name);
	if (ioctl(dm_ctl_fd, DM_DEV_CREATE, dm)) // 0 正常, -1 失败
		die("ioctl DM_DEV_CREATE");
	dev_t dev = (dev_t)dm->dev;

	// 创建 DM 表
    // 首先进行清理，创建设备时带入了大量 dm 配置
	init_dm_ioctl(dm, buf_size, name); 
	dm->target_count = 1; // 一个映射规则: dm_flakey
    // dm 首地址向后偏移 312 字节
    // |  dm_ioctl 312  | dm_target_spec 40  | params + \0  |
    //  ———————————————— ———————————————————— ——————————————
	struct dm_target_spec* spec = (struct dm_target_spec*)(dm + 1); 
	spec->sector_start = 0;
	spec->length = RAMDISK_SECTORS;
	spec->status = 0;
	spec->next = 0;
	strncpy(spec->target_type, "flakey", sizeof(spec->target_type) - 1);
    // 跳过 target_spec
	char* p = (char*)(spec + 1);
    // -1 为保证 最后留一个 \0
	strncpy(p, params, buf_size - dm->data_start - sizeof(*spec) - 1);
	if (ioctl(dm_ctl_fd, DM_TABLE_LOAD, dm))
		die("ioctl DM_TABLE_LOAD (create)");

	// DM_DEV_SUSPEND ioctl 中，如果 flags 为 0 表示激活
	init_dm_ioctl(dm, buf_size, name);
	dm->flags = 0;
	if (ioctl(dm_ctl_fd, DM_DEV_SUSPEND, dm))
		die("ioctl DM_DEV_SUSPEND (activate)");

    // 释放 dm 数组
	free(dm); 
	return dev;
}
```

### 初始化 dm 数组

```c
static void init_dm_ioctl(struct dm_ioctl* dm, size_t buf_size, const char* name)
{
	memset(dm, 0, buf_size);
	dm->version[0] = DM_VERSION_MAJOR;
	dm->version[1] = 0;
	dm->version[2] = 0;
	dm->data_size = (uint32_t)buf_size;
	dm->data_start = sizeof(struct dm_ioctl);
	if (name)
		strncpy(dm->name, name, sizeof(dm->name) - 1);
}
```

## 重新加载 dm-flakey 

本函数主要实现的是从正常状态切换到错误状态，也可以从错误状态切换成正常状态。

```c
static void dm_reload_flakey(const char* name, const char* params)
{
	size_t buf_size = 4096;
	struct dm_ioctl* dm = (struct dm_ioctl*)malloc(buf_size);

	// 加载待生效的 dm 表
	init_dm_ioctl(dm, buf_size, name);
	dm->target_count = 1;
	struct dm_target_spec* spec = (struct dm_target_spec*)(dm + 1);
	spec->sector_start = 0;
	spec->length = RAMDISK_SECTORS;
	spec->status = 0;
	spec->next = 0;
	strncpy(spec->target_type, "flakey", sizeof(spec->target_type) - 1);
	char* p = (char*)(spec + 1);
	strncpy(p, params, buf_size - dm->data_start - sizeof(*spec) - 1);
	if (ioctl(dm_ctl_fd, DM_TABLE_LOAD, dm))
		die("ioctl DM_TABLE_LOAD (reload)");

	// 停一下
	init_dm_ioctl(dm, buf_size, name);
	dm->flags = DM_SUSPEND_FLAG;
	if (ioctl(dm_ctl_fd, DM_DEV_SUSPEND, dm))
		die("ioctl DM_DEV_SUSPEND (suspend)");

	// 再次开启
	init_dm_ioctl(dm, buf_size, name);
	dm->flags = 0;
	if (ioctl(dm_ctl_fd, DM_DEV_SUSPEND, dm))
		die("ioctl DM_DEV_SUSPEND (resume)");

    free(dm);
}
```