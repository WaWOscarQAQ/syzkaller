# MD 阵列成员盘故障方案

## 测试目标

在 VM 内现有的 RAID5 上建立文件系统，让文件 I/O 触及多个条带。在其中若干块成员盘的请求路径上模拟 I/O 失败，观察 RAID5 能否恢复数据，以及原始 BIO、文件系统和应用各自看到什么结果。目前暂时考虑正常 RAID5 阵列。

当前 [`raid5 reshape`](../sys/linux/test/md_raid5_reshape_grow) 直接对 MD 块设备发起一次 32 字节写入和一次 512 字节读取。这个种子可以作为阵列组装和扩容顺序的参考。跨条带测试需要阵列上的文件 I/O，并通过块层观测确认请求实际触及了哪些逻辑条带。

## 第一阶段：在种子中构造单盘故障

在 VM 中先使用常规三盘 RAID5，验证健康阵列收到 `SET_DISK_FAULTY` 后能进入降级状态，并继续正确读写。新增 `sys/linux/test/md_raid5_faulty_member`，以 [`md_raid5_normal`](../sys/linux/test/md_raid5_normal) 为起点。直接使用三块 RAM 盘，复用现有 MD syscall 描述和 [Manager 配置](../manager.cfg)。

### 实现清单

1. 复用正常种子的阵列配置和启动顺序，保留 64 KiB chunk 和现有布局。用 `GET_ARRAY_INFO` 观察启动后的阵列状态，在一个固定逻辑范围写入已知数据。
2. 用 `ioctl$SET_DISK_FAULTY` 标记一块活动成员盘，选择的设备编号须与该成员的 `ADD_NEW_DISK` 参数一致。随后用 `GET_ARRAY_INFO` 和 `GET_DISK_INFO` 查询阵列和目标成员的状态。[现有 MD ioctl 定义](../sys/linux/dev_md.txt#L88)
3. 从同一逻辑范围读回故障前的数据，再写入一组可区分的数据并读回。最后用 `STOP_ARRAY` 清理本轮阵列。
4. **明确种子与独立验收程序的职责边界**：`syz-executor` 执行 `sys/linux/test/*` 种子时只验证调用序列和内核不崩溃，不会校验 `GET_ARRAY_INFO` / `GET_DISK_INFO` 的返回字段，也不会比对 `pread64` 读回的数据内容。因此种子用于固定流程回归；结构体字段校验、读回字节比对和读写字节数检查由独立的测试程序完成。
5. **绕过块设备页缓存**：现有 [`md_raid5_normal`](../sys/linux/test/md_raid5_normal) 以 `O_RDWR` 打开 `/dev/md0`（未带 `O_DIRECT`），同范围先写后读很可能直接命中页缓存而未下发 BIO。验证降级读路径时，应以 `O_DIRECT` 打开设备（保证偏移、长度和缓冲区按 4 KiB 对齐），或在标故障后、读回前显式清缓存（如 `POSIX_FADV_DONTNEED` 或 `echo 3 > /proc/sys/vm/drop_caches`）。

### VM 验收

- 先运行正常种子作为对照，确认阵列能以三个活动成员启动。
- 在独立验收程序中检查 `SET_DISK_FAULTY` 的返回值，以及后续 `GET_ARRAY_INFO` / `GET_DISK_INFO` 输出字段。预期只失去一个活动成员，活动成员数从 3 变为 2，并能从成员状态或内核记录确认故障对应的是选定成员。
- 检查降级读写的返回值、实际读写字节数和读回数据内容。同时观察实际提交到 MD 与成员盘的 BIO，确认读回确实经过了降级的块设备路径，排除只从缓存读回的情况。
- 确认 `STOP_ARRAY` 成功，并能在同一 VM 中重复运行。通过后再进入文件系统跨条带和成员 BIO 故障注入实验。这里的 `SET_DISK_FAULTY` 验证的是 MD 主动标故障后的降级路径。

## 主方案：在成员盘下层注入 I/O 错误

用独立测试进程协调文件 I/O 和故障观测。在一块（单盘故障）或两块（双盘超容错对照）RAM 盘上创建 `dm-flakey` 映射，再把映射设备作为 RAID5 的成员。

```text
单盘故障拓扑（容错范围内）：
文件系统 → /dev/md0（RAID5）
             ├─ /dev/mapper/test-disk0（dm-flakey）→ /dev/ram0
             ├─ /dev/ram1
             └─ /dev/ram2

双盘故障拓扑（超出容错上限，负向对照）：
文件系统 → /dev/md0（RAID5）
             ├─ /dev/mapper/test-disk0（dm-flakey）→ /dev/ram0
             ├─ /dev/mapper/test-disk1（dm-flakey）→ /dev/ram1
             └─ /dev/ram2
```

### 故障注入机制与窗口控制

正常窗口内，DM 将 BIO 转发给底层 RAM 盘。启用 `error_reads` 后，故障窗口内到达该映射的读 BIO 会以错误完成（`DM_MAPIO_KILL`）。写测试单独使用 `error_writes`（`bio_io_error`）。这模拟的是成员盘在请求路径上报告 I/O 失败，映射设备仍可见。已经转发到底层的 BIO 不会因为故障窗口随后开启而被撤回。若测试要求设备消失或精确控制某个已在途 BIO 的完成时刻，应另做对应实验。[Linux `dm-flakey` 文档](https://docs.kernel.org/admin-guide/device-mapper/dm-flakey.html)

需要注意，`dm-flakey` 判断健康/故障窗口的粒度是**秒级**（`(jiffies - start_time) / HZ`），而 RAM 盘上的单次 I/O 为微秒级，使用周期性 `up/down` 窗口很难稳定让目标负载命中故障。建议采用以下做法：

- 数据准备与文件系统初始化阶段使用正常映射（或仅处于健康窗口）。
- 准备完成后、**发起目标负载之前**，将目标映射切换为 `up_interval=0` 的固定故障窗口表（如 `0 60`），然后启动测试负载。这样既不会在负载运行中途因重载 DM 表引入暂停干扰，也能稳定保证目标成员 BIO 命中故障窗口。
- 如后续希望在不叠加 DM 层的前提下精确按次数、概率或方向注入错误，可结合内核自带的 `CONFIG_FAIL_MAKE_REQUEST`（`/sys/block/<dev>/make-it-fail`）作为补充对照。

### 容量、元数据与环境前置项

- **RAM 盘容量与跨条带空间**：当前 [VM 构建脚本](../build-md-vm.sh) 配置 `CONFIG_BLK_DEV_RAM_SIZE=4096`（单盘 4 MiB）。在 3 盘 RAID5、64 KiB chunk 下，单个完整数据条带为 128 KiB；若继续沿用 2 MiB/盘（阵列总计 4 MiB，用满单盘也不足 8 MiB），建立 `ext4` 后元数据与日志占比高，难以稳定分配连续跨多条带的大文件。主方案实验需将 `CONFIG_BLK_DEV_RAM_SIZE` 调大（如 16384 或 32768，即 16–32 MiB，同时确认不影响现有种子假设），并在写入测试文件后用 `filefrag -v` 或 `FIEMAP` 确认物理 extent 确实跨越了多个 128 KiB 条带。
- **元数据版本与 `badblocks` 配置**：实验前需明确固定 RAID5 使用 0.90 还是 1.2 元数据，以及是否启用 `badblocks`（0.90 不支持 `badblocks`，1.2 默认启用），因为二者会直接决定写失败时 RAID5 是先记坏块还是直接标盘故障。
- **内核与镜像依赖**：
  - 当前测试内核已启用 `CONFIG_BLK_DEV_DM`、`CONFIG_FTRACE`、`CONFIG_BLK_DEV_IO_TRACE`，但 **`CONFIG_DM_FLAKEY` 尚未启用**；建议在 [VM 构建脚本](../build-md-vm.sh) 中一并启用 `CONFIG_DM_FLAKEY`，并按需开启 `CONFIG_DYNAMIC_DEBUG` 以查看 `raid5` / `dm-flakey` 的调试日志。
  - 当前 Debian Trixie 最小镜像未预装 `dmsetup` 和 `mdadm`，需在构建镜像时补装（同时确认 `e2fsprogs` 包含 `mkfs.ext4` 与 `filefrag`），或在独立测试进程中直接通过 `/dev/mapper/control` 与 MD ioctl 完成映射和阵列管理。
- **与现有 syzkaller 描述的隔离**：现有 [MD 描述](../sys/linux/dev_md.txt) 将 `ADD_NEW_DISK` 的成员主设备号限定为 `RAMDISK_MAJOR`。主方案由独立测试程序组装阵列并使用 DM 映射设备的设备号，继续保留现有种子的 RAM 盘约束。

## 对照组与时序

| 组别 | 成员盘布局 | 用途 |
| --- | --- | --- |
| 原始基线 | 三块原始 RAM 盘 | 确认测试负载确实跨条带，记录正常完成状态和数据 |
| 映射基线 | 一块（或两块）`dm-flakey` 映射，I/O 全部落在健康窗口内 | 检查加入 DM 后，BIO 的拆分、时序或结果是否有变化 |
| 单盘故障组 | 与单盘映射基线相同，目标成员的读或写命中故障窗口 | 确认单盘 BIO 失败时，RAID5 和文件系统能否吸收错误并保持数据正确 |
| 双盘故障组 | 两块 `dm-flakey` 映射同时处于故障窗口（超出 RAID5 容错上限） | 负向对照，确认多盘失效时错误确实传播到上层，不会静默返回错误数据 |

四组使用相同的文件系统参数、阵列几何、元数据版本、`badblocks` 配置、测试数据和 I/O 范围。每轮开始前确认阵列和数据处于预期初始状态。测试负载运行期间保持映射表固定，避免把重新加载映射表造成的暂停混入结果。若某轮采用周期窗口，对故障组重复测试，只把确认命中目标成员 BIO 的轮次计入故障结果。

## 观测与结果判定

### 观测要点

1. **确认覆盖范围。** 先通过 `filefrag -v` / `FIEMAP` 确认文件布局跨多个条带，再记录发到 MD 的逻辑扇区范围，并对照成员设备上的请求，确认测试实际触及多个条带。单次大文件读写是否产生预期的 BIO，以实际观测为准。
2. **确认故障命中。** `md`、`dm` 和 `brd`（RAM 盘）均为 bio-based 驱动，会触发 `block_bio_queue` 与 `block_bio_complete`。但需注意：**在 `dm-flakey` 的 `error_reads`（`DM_MAPIO_KILL`）和 `error_writes`（`bio_io_error`）路径下，BIO 在 DM 层即被截断返回，不会向底层 `/dev/ram0` 产生 `block_bio_remap` 或完成事件。** 因此故障命中应以 **`dm-*` 映射设备号**上的 `block_bio_queue` 和 `block_bio_complete`（非零错误码）为准，结合扇区范围、读写方向和时间关联事件。首轮让目标负载独立运行，减少其他 I/O 干扰。
3. **确认上层行为与阵列状态。** 记录 `/dev/md0` 上层 BIO 的完成状态、应用可见的返回值和读回数据，写测试同时记录 `fsync()` 的结果，并结合 `GET_ARRAY_INFO` / `GET_DISK_INFO` 与 sysfs（如 `state`、`errors`、`bad_blocks`）记录成员盘状态变化。[Linux BIO 完成语义](https://docs.kernel.org/filesystems/api-summary.html)

### RAID5 读写错误处理预期说明

判定结果时，需要区分 RAID5 内核对成员读错误与写错误的不同恢复机制，避免误判：

- **读故障（`error_reads`）不一定会把成员盘标为 `faulty`**：当健康成员盘返回读错误时，RAID5 会通过另外两块盘重建数据，并尝试向故障成员盘**回写重建数据以修复坏扇区**（`R5_ReWrite` / `fix_read_error`）。因为仅启用了 `error_reads`、写操作仍然成功，RAID5 会认为扇区已修复，该成员盘继续保持 `active/in_sync`（除非累计读错误超过 `max_read_errors` 阈值）。此时完整观测链路为：`dm-0` READ 失败 → 另两盘 READ → `dm-0` WRITE 回写成功 → `/dev/md0` READ 成功。
- **写故障（`error_writes`）受 `badblocks` 机制影响**：在支持并启用 `badblocks` 的阵列（如 1.2 元数据默认配置）上，单次或少量写失败会优先记录到成员盘的 `bad_blocks` 列表，成员盘不一定立即被踢出；而在 0.90 元数据或禁用 `badblocks` 时，写失败通常会直接触发 `md_error()` 将成员盘标为 `faulty` 并进入降级态。

### 结果判定表

| 观察结果 | 判定 |
| --- | --- |
| 单盘故障组：目标 `dm-*` 成员 BIO 失败，MD BIO 成功，读回数据正确 | RAID5 在这次请求中吸收了成员错误；进一步结合 `dm-*` 回写事件、`bad_blocks` 和成员 `state`，区分是“重写修复/记录坏块（盘仍在线）”还是“触发标故障降级” |
| 单盘故障组：目标 `dm-*` 成员 BIO 失败，MD BIO 也失败 | 错误传播到了阵列上层。检查其他成员状态、阵列是否已提前降级及请求类型，判断该次失败是否符合预期 |
| 双盘故障组：两块 `dm-*` 成员 BIO 失败，MD BIO 与上层 I/O 报错 | 符合 RAID5 超出单盘容错上限的预期；确认文件系统与上层未静默返回错误数据 |
| 应用报错，但未确认目标 `dm-*` 成员 BIO 失败 | 这轮无法归因于预定的故障注入 |
| 映射基线已经失败 | 先检查映射、阵列组装、容量与测试负载，再解释故障组结果 |

## 管理面故障作为补充

- 外部运行 `mdadm --fail`，或由独立测试进程调用 `SET_DISK_FAULTY`，适合检查 MD 收到主动标故障请求后如何降级。即使与文件 I/O 并行，也要用观测确认动作发生时是否已有目标 BIO 在途。
- 在同一份种子里追加 `SET_DISK_FAULTY`，适合验证固定调用顺序下的状态变化。同步 I/O 可能已经返回，缓冲写也可能当时只进入页缓存，是否与成员盘 I/O 重叠取决于运行时。
- `HOT_REMOVE_DISK` 要改变阵列成员关系。在当前内核中，这条 ioctl 会走 MD 暂停路径，RAID5 会检查成员是否仍标为已同步或还有未完成请求，可能返回 `EBUSY`。标故障和移除应分别记录结果。如果要模拟虚拟设备从总线上消失，使用支持热拔插的虚拟设备单独测试。[Linux MD 管理接口](https://docs.kernel.org/7.0/admin-guide/md.html)
