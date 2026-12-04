**外层大循环：阵列生命周期状态池调度（Macro-State Exploration）**
   - 维护一个**存储阵列状态语料库**（通过 VM 快照或 `ublk` 内存盘 CoW 快照保存），节点包括：健康 3 盘 RAID5、单盘降级态、`reshape` 扩容/缩容进行中、`recovery` 重建热备盘进行中、含 `badblocks` 记录的 v1.2 阵列等。
   - 外层按**内核覆盖率（KCOV）+ 阵列状态转移新颖度**挑选起始状态快照，启动内层小循环；内层一旦探索出新的复合状态（如 `reshape` 中途降级又热加新盘），就将该状态快照反哺回外层池。

**内层小循环：跨层状态感知的「管理操作 + 文件 I/O + 底层精准故障」协同交互（Micro-Step Interaction）**

在每一步 $t$ 中，内层循环如下：

**① 实时采集跨层状态 $S_{t-1}$**：

**RAID 内核状态**：读取 `/sys/block/mdx/md/` 下的状态信息：
- `array_state` 阵列状态：
    - `clean`：可读写运行下，无进行中的写操作，元数据与校验状态干净
    - `active`：可读写运行下，有活跃写 I/O，校验/元数据可能处于脏状态
    - `readonly`：只读运行下，拒绝所有写请求且不会自动转读写
    - `broken`：失效盘数超过容错上限，阵列已损坏
    - `write-pending`：**正在等待超级块元数据更新落盘**
    - `active-idle`：写 I/O 空闲，等待 `safe_mode_delay` 到期回落至 `clean`
    - `read-auto`：当前只读，收到首个写请求后会自动切为可读写
    - `inactive`：已配置部分参数或成员盘，但尚未启动运行
    - `clear`：阵列清空，无配置与成员盘
    - `suspended`：阵列处于挂起/暂停状态
- `sync_action` 内核后台线程状态：
    - `idle`：空闲，无后台同步任务
    - `resync`：重新计算并同步校验块
    - `recover`：热备盘/新盘重建同步
    - `reshape`：热扩/缩容或在线变更布局/chunk
    - `check`：全盘巡检数据与校验一致性，不会修改
    - `repair`：全盘巡检并自动覆写修正不一致的校验块
    - `frozen`：冻结后台同步线程，阻止自动启动同步
- `degraded`：缺失/降级的成员盘数量
- `sync_completed`同步任务实时进度，定位正在同步的扇区：
    - `已完成扇区 / 总扇区`
    - `delayed`：同步任务已触发，礼让其他共享底层盘的阵列的竞争 I/O 请求
    - `none`
- `mismatch_cnt`：`check`/`repair` 发现的校验不一致扇区计数（可直接作为非崩溃一致性 Oracle）
- `reshape_position`：在扩/缩容状态下，进度到了第几个扇区（未进行时为 `none`）
- `reshape_direction`扩/缩容推进方向：
    - `forwards`
    - `backwards`
- `level` / `raid_disks` / `chunk_size` / `layout` / `component_size` / `metadata_version`：和阵列 personality 有关数据，没什么用，一些普通信息
- `consistency_policy`一致性保护策略：
    - `resync`
    - `bitmap` 
    - `ppl` 
    - `journal`
- `max_read_errors`：累计可纠正读错误踢盘阈值：默认 `20`
- `fail_last_dev`：最后一块存活盘报错时是否强制标故障
- `stripe_cache_size (RAID5)`：条带缓存容量上限；
- `stripe_cache_active (RAID5)`：当前活跃条带数
- `rmw_level (RAID5)`：RMW 策略开关
- `journal_mode (RAID5)`日志模式：
    - `write-through`：直写模式，数据与校验先记入日志盘，同时直接写向各 RAID 成员盘，等真正落到 RAID 成员盘后才返回上层 I/O 完成
    - `write-back`：回写缓存模式，写入先进入缓存阶段，只要成功写进日志盘就立刻向上层返回完成
- `dev-ublkbx/state` 成员盘状态：
    - `in_sync`：数据同步
    - `faulty`：故障（踢出读写路径，存在未确认坏块）
    - `spare`：热备盘，尚未同步完成，等待或正在 `recover`
    - `write_error`：触发过写错误，常与 `faulty`、`want_replacement` 等组合出现
    - `want_replacement`：标记待替换
    - `replacement`：正在作为替换盘同步
    - `blocked`：存在未落盘确认的坏块记录，I/O 暂时阻塞等待确认
    - `write_mostly`：优先从其他盘读，降低该盘读负载
    - `failfast`：开启快速失败模式，跳过底层重试直接上报错误
    - `journal`：作为 RAID5 写日志成员盘
    - `external_bbl`：由外部管理的坏块表标志
- `dev-ublkbx/errors`：发生过可纠正读错误的累计次数
- `dev-ublkbx/bad_blocks`记录已持久化写入超级块的坏块列表：
    - `<起始扇区> <扇区数>`，`0.90` 版本恒为空
- `dev-ublkbx/unacknowledged_bad_blocks`：刚发现但尚未写入超级块确认的坏块列表
- `dev-ublkbx/slot`成员盘在阵列中的逻辑槽位号：
    - `<int>`
    - `none`
    - `journal`
- `dev-ublkbx/offset`：数据区起始扇区偏移（`1.2` 元数据非零）
- `dev-ublkbx/new_offset`：reshape` 迁移后新偏移
- `dev-ublkbx/size`：有效容量
- `dev-ublkbx/recovery_start`：热备盘重建进度扇区（完成后为 `none`）
- `dev-ublkbx/ppl_sector`：启用 PPL 时日志区在成员盘上的起始扇区
- `dev-ublkbx/ppl_size`：启用 PPL 时日志区在成员盘上的大小

**逻辑到物理映射**：通过 `FS_IOC_FIEMAP` 和 RAID 逻辑到物理的扇区映射公式，实时算出当前文件数据块、校验块、MD 超级块、bitmap/PPL 落在的 `ublk` 盘数和精确 LBA 号：
- 使用 `ioctl(fd, FS_IOC_FIEMAP, fm)`，内核返回`file_extent`：
    - `fe_logical`：文件内部偏移
    - `fe_physical`：在 /dev/md0 上的起始逻辑字节偏移
    - `fe_length`：连续字节长度
    - `fe_flags`：分配状态，过滤没有落盘或关联在 inode 中的无效目标
- 使用 RAID5 映射公式进行计算：
    - chunk 号和 chunk 内偏移：
        - $\text{c\_idx} = \text{fe\_logical} \div \text{(c\_size / 512)}$
        - $\text{c\_offset} = \text{fe\_logical} \% \text{(c\_size / 512)}$
    - 计算条带编号和条带内数据编号，D 是磁盘数：
        - $\text{s\_idx} = \text{c\_idx} \div \text{D}$
        - $\text{s\_offset} = \text{c\_idx} \% \text{D}$，在条带的第几个 chunk 上
    - 根据实际情况，计算校验盘槽位和数据盘槽位（这里有多种情况）
    - 计算成员盘上的物理 LBA：
        - $\text{member\_lba}=\text{s\_idx} \times \text{c\_size}​+\text{c\_offset}+\text{rdev.data\_offset}$

**② 状态制导生成下一步动作 $a_t$**：

**管理动作**：只生成在 $S_{t-1}$ 下合法的 ioctl/sysfs 系统调用：

- 根据  **①** 获得的转台生成合法系统调用：
    - 健康态：可采样`SET_DISK_FAULTY`、触发 `check` / `repair`、设置 `want_replacement`、启动 `reshape`、切换 `rmw_level` 等；
    - 存在坏盘时：优先采样 `HOT_REMOVE_DISK` 拔掉坏盘 → `HOT_ADD_DISK` 插入新盘触发 `recover` 重建；
    - 后台同步进行中：可采样 `frozen`（暂停重建）、调整同步速率、或并发触发替换/停阵。
- 为系统调用加上终点：
    - 终止对马上到达容错上限的盘进行新的磁盘破坏；
    - 当一个盘已经显示 broken，就说明当前探索路径已经到达终点，之后不会再次从这条路径继续探索

**负载动作**：主要通过上层文件读写的方式探索 RAID 变化状态：

- 部分条带写：只对条带或者 chunk 读写一部分。内核没法直接覆盖整条带，必须走 RMW 或 RCW，先读出旧数据/旧校验，再 算出新校验并写回。
- 跨 chunk / 条带读写：让一次 I/O 故意横跨 chunk 或条带，同时命中不同成员盘上的数据块和校验块，尝试触发多 `stripe_head` 并发锁竞争和边界计算错误。
- 使用 `fsync` 强制把强制 fs 把脏数据页、日志、inode 元数据写入块层。同时触发 MD 超级块同步和 RAID5 日志落盘。
- 绕过 VFS_cache：
    - 写文件时使用`O_DIRECT`绕过页缓存与预读
    - 读之前执行`sync()`，写入 `/proc/sys/vm/drop_caches = 3`，清空残留页缓存及 fs 元数据缓存。
- 绕过 `strip_cache`：
    - 将 `/sys/block/mdx/md/stripe_cache_size` 缩至最小值 17，释放大部分旧条带缓存；
    - 向独立临时文件执行足够长度的 O_DIRECT 写入并 fsync；
    - 最后恢复 `stripe_cache_size` 为默认值，并再次清页缓存，确保后续读请求 100% 落到底层 ublk 目标 LBA。

**故障动作（`ublk` 执行）**：根据①算出的精确物理 LBA，精准注入故障：

- 破坏单扇区：ublk 根据之前的 io 信息收集，对某个单独的磁盘扇区返回 -EIO，其他扇区正常；
- 慢盘读取：ublk 在收到磁盘读取请求之后，进行一定时间的时延再返回。
- 元数据破坏：ublk 截获超级块或 PPL 所在 LBA 的读写，按语义定向篡改关键字段，然后重新计算并写回合法校验和：
  - 改小某盘的 events 事件号；
  - 篡改 raid_disk 槽位号、reshape_position 或 recovery_cp 断点位置；
  - 篡改 badblocks 表中的扇区范围或重叠区间；
  
三个步骤结合步骤是：首先进行故障动作，对选定盘进行标注；之后触发负载动作输入文件读写；趁着还在故障恢复期进行触发管理动作。




  

  
- **③ 单步反馈剪枝 + 多层 Bug 预言机（Oracle）**：
    - 如果某步管理调用返回无意义的 `EINVAL`，当场回退剪枝；
    - 每一步结算时同时运行**三层 Oracle**：
    1. 内核崩溃/死锁检测（KASAN / Warning / Hung task）；
    2. 应用层静默数据损坏检测（Silent Data Corruption，对比文件期望内容与错误传播语义）；
    3. `ublk` 盘上元数据一致性检测（实时核对盘上超级块校验和、事件号与内核内存状态是否失步）。
