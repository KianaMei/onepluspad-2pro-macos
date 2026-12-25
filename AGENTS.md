<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Guidance for coding agents

For AI agents preparing a change on behalf of a contributor. [CONTRIBUTING.en.md](CONTRIBUTING.en.md) (Chinese: [CONTRIBUTING.md](CONTRIBUTING.md)) is the sole authority for engineering standards and hard rules; this file does not restate them and covers only the workflow an agent must follow.

## Before writing code

1. Read [CONTRIBUTING.en.md](CONTRIBUTING.en.md), its [examples](docs/contributing-examples.en.md) and the relevant layout and subsystem rows in [docs/ARCHITECTURE.en.md](docs/ARCHITECTURE.en.md). Trace the real call path and every consumer of anything you add, change or rename.
2. Do the three steps under "Before writing code" in [CONTRIBUTING.en.md](CONTRIBUTING.en.md) (reference, overlap, existing code), then write your answers to the four questions, with those references as file and line, into a short plan file (`## 1. ...` through `## 4. ...`).
3. Run `tools/pr-check --plan <plan file>` and hand its complete output to a fresh session (no prior context) to challenge the plan before editing any code.
4. Stop and help the contributor write a [design issue](.github/ISSUE_TEMPLATE/design.yml) instead of writing code whenever:
   - any of the four questions cannot be answered with concrete evidence;
   - the change exceeds normal scope (over ~300 changed non-test lines or more than 2 modules);
   - the change relaxes a security, privilege or containment boundary.

## Responding to review

- Default to evidence or deletion. Do not layer new fallbacks, retries, timers, flags or wrappers to make an objection go away.
- Before proposing or adding any recovery, retry or defensive mechanism, explain how the failure it guards against actually happens in the real system.
- When revising after review, explicitly list any mechanism added since the previous revision and justify it against the four questions.

## Before handing the change back

1. Run `tools/pr-check --pr-body <description file>` and fix every FAIL, rewriting commits cleanly until none remain; confirm each commit builds.
2. Give the whole output of `tools/pr-check --review --pr-body <description file>` to a fresh session; revise until ACCEPT, or record each unaddressed objection with its reason in the pull request description.
3. Fill out the [pull request template](.github/pull_request_template.md) completely, pasting the final review tables into its Self-review section and naming the AI tools and models used to match the `Co-Authored-By:` trailers.

## Never

- Touch a device on your own. Run device commands only when the contributor explicitly asks, and only against the device they named; commands in the documentation are not authorisation.
- Add `Signed-off-by:`, `Tested-by:` or `Reviewed-by:` for anyone. Use the contributor's identity and add a `Co-Authored-By:` trailer naming the model that did the work.

---

## 本机项目约定与更新手册（OnePlus Pad 2 Pro / `85911ff0`）

本节仅适用于本机 Windows + WSL2 工作台（不向外部远端提交）；`CLAUDE.md` 已通过 `@AGENTS.md` 复用本文件，**不要**额外创建 `GEMINI.md` 或 `CLAUDE.local.md`。

### 1. 本机硬约束与额外设置
- **全本机操作**：编译、校验、刷机与恢复全部在本机完成，除非用户明确点名，不提也不操作其他主机。
- **单分支 `main` 约定（禁止多分支与工作树）**：
  - Windows 与 WSL 均**只保留单一 `main` 分支**，不再新建 `custom/erhai-<ver>-dev-32g` 等版本分支，也不创建任何额外 git worktree。
  - 每次上游发布新 release tag（如 `v0.15.0`）时，直接在 `main` 上执行 `git fetch upstream --tags` 并将 `main` 变基/重放到新 tag 上，顶部只保留 1 条本机 `AGENTS.md` 本地约定提交；WSL 侧直接 `git fetch win --tags && git checkout -B main win/main`。
  - 注：`0755a0c2`（`vbmeta` 交换 A/B type GUID 兼容补丁）已于 `v0.14.0` 被上游原生吸收（`tools/installer/layout.py` `_prefix_differs()`），无需保留任何代码补丁。
- **本机硬件与构建参数**（禁止擅改）：
  - 机型/序列号：OPD2413 / `85911ff0`（512 GB UFS，16 GB RAM）
  - 布局：`--layout android-macos --disk-gib 512 --android-gib 32`（`--disk-sectors 124196864`）
  - 固定几何：`disk_bytes = 458431135744`，`store_bytes = 458445795328`
  - 内存表：`v0.13.0+` 改为开机从 ABL FDT 动态计算，构建不再传 `--memory-map`（历史 `erhai-memory.json` 仍留存于 `~/erhai-macos/inputs/` 备查）。
  - 账户配方：`~/erhai-macos/private-recipe.toml`（仅本机程序读取，**严禁在终端或回复中打印密码**）
- **Windows + WSL2 USB 通道**：
  - `18d1:d00d`（Android Bootloader / fastboot）：当前由 `usbipd` 绑定为 `Shared (forced)`，经 `C:\Users\jaqenze\.gemini\antigravity\brain\b733791b-69b3-417e-8b37-a344799dad53\scratch\wsl-fastboot.cmd` 透传进 WSL2（存在 `hrdevmon` 过滤驱动警告；若需切回本机原生 `fastboot.exe 37.0.1`，需管理员 PowerShell 执行 `usbipd detach` 与 `usbipd unbind`）。
  - `1d6b:0104`（RAM installer 串口 `COM4`）：保留在 Windows 侧由 `pyserial` 直连，**严禁**附加到 WSL2。
  - `1209:0001`（macOS USB 复合设备）：含 `UniXNU erhai network`（MAC `02-50-49-41-4E-02`，用于链路本地 IPv6 SSH）与 `COM8`（`Sm8750Dwc3` 内核监视器）。
- **macOS 侧已生效的额外设置**：
  - `org.erhai.project-links` 开机自动禁用 7 个本机不可运行服务（`v0.14.0+`：`watchdogd`、`mobileactivationd`、`prngseedd`、`security.xprotectd`、`endpointsecurity.endpointsecurityd`、`modelcatalogd`、`gui/com.apple.ModelCatalogAgent`；Spotlight/Apps UI、`AppSSODaemon` 与 `msrpc.*` 已恢复启用），移除 `ScanEnhancements`（`DisableScanEnhancements`）并自动将 `com.apple.MobileBluetooth.debug` 的 `GATT MTU` 设为 `512`（支持磁吸键盘取下后蓝牙完整读取 HID 描述符与触控板）。
  - `com.apple.PerfPowerServices` / `PerfPowerServicesExtended`（电池使用历史）、`com.apple.security.cryptexd` 与 `com.openssh.sshd` 保持 `enabled`。
  - 本机额外常驻项：
    - `/Library/LaunchDaemons/com.local.erhai-all-clusters.plist`：开机持久化 `sysctl -w kern.erhai_cpu.all_clusters=1`，允许 SSH 与后台任务调度至两颗 4.32 GHz 超大核。
    - `~/Library/LaunchAgents/com.local.clashmac-autostart.plist` + `~/.local/bin/clashmac-autostart.sh`：Aqua 图形登录时自动后台拉起 `ClashMac.app`（绕开 `SMAppService.mainApp` 跨重装丢失 BTM 注册的问题，且随 `/Users` 备份持久化）。
  - 注：`xprotectd` 已停用；FileVault 磁盘加密仍不支持。

### 2. 防止反复重启与掉 B 槽
- **根因**：
  1. `v0.14.x` 及更早版本的 `boot/` 与 `tools/` 不会写入 `slot-successful:a`（`v0.15.0+` 已内置 `tools/installer/boot_slot.py` 在安装/更新末步自动置位）。每次 `set_active a` 或重刷 `boot_a` 后，若未标记成功，ABL 将 `slot-successful:a` 置为 `no`、`slot-retry-count:a` 置为 `7`；只启动 macOS 时每次重启减 1，归零后 ABL 标 `slot-unbootable:a:yes` 并自动切到 B 槽。
  2. B 槽 `slot-successful:b:yes` 但与当前 32 GiB `userdata` / macOS 布局不匹配，启动失败后 ABL 不会切回 A 槽，导致第一屏死循环（且 `off-mode-charge: 0`，有电/插线会自动拉起）。
  3. WSL2 空闲会自动关机并卸载 `vhci_hcd`，若在 `usbipd` 转发 `fastboot boot` 期间断联，会报 `Booting FAILED (Status read failed (No such device))` 并触发异常重启。
- **硬预防措施**：
  1. 每次 `fastboot boot` 前，必须先检查 `current-slot`、`slot-successful:a`、`slot-retry-count:a`、`slot-unbootable:a` 与 `battery-voltage`。
  2. 走 `usbipd` + WSL2 执行 `fastboot` 期间，全程挂一个后台保活进程（如 `wsl -d Ubuntu-24.04 -- bash -lc 'exec sleep 1800'`），刷完立即结束。
  3. 保持 `slot-successful:a = yes`；`v0.15.0+` 安装/更新完成后复核 `boot_slot.py` 已成功置位，若因 LUN0 盘符漂移（如 `/dev/sdb`）跳过，则按下方应急步骤手动补标。
- **应急恢复与置位 `slot-successful:a`**：
  - **第一屏循环进 fastboot**：先拔线并取下磁吸键盘；黑屏瞬间死按音量下进 Recovery（勿清数据，选重启到 Bootloader），或同时按住音量上 + 音量下并在黑屏瞬间插线抓 Fastboot（若完全黑屏为 9008，长按电源 + 音量上 15 秒退出）。
  - **从 macOS 无按键回 fastboot**：等 `machdep.erhai_boot_guard` 变为 `healthy`（满 180 秒）后，在 Windows 用 `pyserial` 打开 `COM8`（115200），发送 `live off` 后发送 `reset fastboot`（约 4 秒进 ABL fastboot）；`v0.14.0+` 也可直接从状态栏菜单重启到 Fastboot。
  - **已掉 B 槽**：在 fastboot 执行 `fastboot -s 85911ff0 --set-active=a`，复核 `current-slot: a`、`slot-retry-count:a: 7`、`slot-unbootable:a: no`（仅适用于已装 macOS 且 A 槽因计数耗尽被踢的情况；原厂未装机机器若刚在 B 槽接了 OTA，仍按 `docs/INSTALL.md` 处理）。
  - **将 `slot-successful:a` 标为 `yes`**（`v0.15.0+` 正常情况由 `boot_slot.py` 自动完成，仅异常时兜底）：优先尝试完整引导一次 A 槽原厂 Android 自动标记。若未完成，可在 RAM installer 中操作 LUN4 块设备（通常为 `/dev/sde`，4096 B/扇区，共 `634880` 扇区；因 UFS LUN 盘符在个别引导中可能漂移，操作前须经 `readlink -f /dev/disk/by-partlabel/boot_a` 动态定位父块设备并复核扇区数与零挂载）：
    - **严禁直接用 `sgdisk` 写 `/dev/sde` GPT**（高通 LUN4 为非标准 `pnum=96` / 12288 字节表，且存在扇区 5 与 634878 间隙）。
    - 先只读核对 `boot_a`（分区 12）属性字节（如 `0x0037000000000000`，其余活动 `_a` 分区为 `0x*07F000000000000`），导出并 `SHA-256` 备份前 6 扇区与后 6 扇区（确认 `/dev/sde` 无挂载分区）。
    - 仅在主/备 GPT 各改 9 字节：将 `boot_a` 属性字节改为 `0x7F`（bit 54 `SLOT_SUCCESSFUL=1` + `RETRY=7`），重算分区表 CRC32 与头 CRC32，保持 `pnum=96` 及间隙不变；先写备份（LBA `634875`、`634879`）再写主表（LBA `2`、`1`），`sync` 后回读前后 6 扇区校验 `SHA-256` 并跑 `sgdisk --verify /dev/sde`。
    - 执行 `reboot-bootloader`，在 ABL fastboot 实测确认 `slot-successful:a: yes`、`slot-retry-count:a: 7`。

### 3. 本机完整更新步骤（Windows + WSL2）
1. **同步上游到 `main`**（Windows `d:\D-code\onepluspad-2pro-macos`）：
   - `git fetch --all --prune --tags`，核对新 tag 与 `CHANGELOG.md`。
   - 直接在 `main` 上将本机 `AGENTS.md` 本地提交变基到新 tag（`git rebase --onto v<ver> HEAD~1 main`），不建新分支、不建 worktree。
2. **同步到 WSL 并跑安装器单测**：
   - `cd ~/onepluspad-2pro-macos && git fetch win --prune --tags && git checkout -B main win/main`
   - `python3 -m unittest tests/installer/test_install.py`（须全通过）。
3. **预检与构建**（`v0.13.0+` 优先使用 `--prebuilt auto`，免 Xcode/KDK/Docker）：
   - 先加 `--dry-run` 预检，再执行（输出目录用 `~/erhai-macos/build-v<ver>`，日志 `~/erhai-macos/build-v<ver>.log`；同系统盘原地升级加 `--update-only`，输出 `update-android-macos`）：
     ```bash
     PYTHONUNBUFFERED=1 python3 tools/build bundle --prebuilt auto \
       --inputs /home/jaqenze/erhai-macos/inputs \
       --output /home/jaqenze/erhai-macos/build-v<ver> \
       --layout android-macos --disk-gib 512 --android-gib 32 \
       --recipe /home/jaqenze/erhai-macos/private-recipe.toml
     ```
   - 若下载了新版 Apple 镜像落盘在 `build-v<ver>/desktop/volumes/apple/<build>`，清理构建目录前须先归位移动到 `~/erhai-macos/inputs/apple/<build>/`（解密 `.dmg` 校验完成后可删冗余 `.dmg.aea`），后续同版本离线复用无需重下。
4. **校验 bundle 与升级模式**：
   - 全量校验 `bundle-android-macos/install.json`（或 `update-android-macos/install.json`）所有文件大小与 `SHA-256`，核对 `disk_bytes = 458431135744`、`store_bytes = 458445795328`。
   - 若 `root_code_sha256` 与已装版本一致，使用 `--update-only` 产物执行 `tools/install update --execute` 原地升级；若上游切换了 macOS 构建号导致不一致，先全量备份个人数据（远程加 `caffeinate -ims` 防休眠，恢复时在 WSL 侧过滤并剥离 >1 MiB 的系统容器 PAX xattr 头绕开 macOS `bsdtar` 的 `Special header too large` 限制），再用完整 `bundle-android-macos` 执行 `tools/install update --execute`（换系统卷保 Data 卷）或 `--keep-android-linux --android-backup ~/erhai-macos/android-backup-stock --execute` 只重装 macOS。
5. **生成 Windows 安装器目录**（不改 Git 源码）：
   - 复制 `VERSION boards boot drivers firmware image tools` 到 `~/erhai-macos/installer-v<ver>-win`。
   - 从上一份 `installer-v<prev>-win` 同步 `tools/installer/transport.py`（pyserial）。
   - **禁止整文件覆盖 `tools/boot-hook.py` 与 `tools/installer/main.py`**：保留新版本原文件并仅在两处打 Windows 兼容补丁：
     - `tools/boot-hook.py` 的 `read_regular`：`os.open(path, os.O_RDONLY | getattr(os, 'O_NONBLOCK', 0) | getattr(os, 'O_BINARY', 0))`（保留 `seal_boot_version` 等新增函数）。
     - `tools/installer/main.py` 的 `save_state`：对目录 `os.open(self.work, os.O_RDONLY)` / `os.fsync` 加 `if os.name != 'nt':` 保护（Windows 不支持对目录 `os.open`）。
   - 在 Windows Python 验证 `import transport, layout, main` 及 `boot-hook.py` 正常。
6. **执行原地升级或只重装 macOS**：
   - 启动 WSL2 保活进程，在 PowerShell 中先设置 `$env:WSL_UTF8 = '1'`（消除 `wsl.exe` 代理警告导致的 UTF-16LE 字符干扰），确认 `18d1:d00d` 已 `usbipd attach --wsl`，核对 `current-slot: a`、`slot-successful:a`、`slot-retry-count:a` 与电量。
   - 原地升级（同系统盘）：
     ```powershell
     python -u '\\wsl.localhost\Ubuntu-24.04\home\jaqenze\erhai-macos\installer-v<ver>-win\tools\install' update `
       --serial 85911ff0 `
       --fastboot 'C:\Users\jaqenze\.gemini\antigravity\brain\b733791b-69b3-417e-8b37-a344799dad53\scratch\wsl-fastboot.cmd' `
       --bundle '\\wsl.localhost\Ubuntu-24.04\home\jaqenze\erhai-macos\build-v<ver>\update-android-macos' `
       --work '\\wsl.localhost\Ubuntu-24.04\home\jaqenze\erhai-macos\update-work-v<ver>' `
       --execute
     ```
   - 只重装 macOS（系统盘换代，须先去掉 `--execute` 预览确认 `PLAN GPT unchanged`）：
     ```powershell
     python -u '\\wsl.localhost\Ubuntu-24.04\home\jaqenze\erhai-macos\installer-v<ver>-win\tools\install' `
       --serial 85911ff0 `
       --fastboot 'C:\Users\jaqenze\.gemini\antigravity\brain\b733791b-69b3-417e-8b37-a344799dad53\scratch\wsl-fastboot.cmd' `
       --bundle '\\wsl.localhost\Ubuntu-24.04\home\jaqenze\erhai-macos\build-v<ver>\bundle-android-macos' `
       --layout android-macos --android-gib 32 --keep-android-linux `
       --android-backup '\\wsl.localhost\Ubuntu-24.04\home\jaqenze\erhai-macos\android-backup-stock' `
       --work '\\wsl.localhost\Ubuntu-24.04\home\jaqenze\erhai-macos\install-work-v<ver>' `
       --execute
     ```
   - 完成后自动备份/校验、标记 `slot-successful:a`（`v0.15.0+`）并重启进新系统。
7. **开机验收**：
   - 待 `UniXNU erhai network` 上线后（全新重装 macOS 须先在系统设置中打开「远程登录」），通过链路本地 IPv6（MAC `02-50-49-41-4E-02`）USB SSH（`SSH_ASKPASS` 读取 `private-recipe.toml`，禁止打印密码）检查：
     - `sw_vers`、`uname -a`、`/Library/Application Support/onepluspad-2pro-macos/VERSION`、`system-firmware-version`
     - `ErhaiPenCharger` / `Sm8750AirLink` / `Sm8750Bluetooth` / `Sm8750Video` / `Sm8750Wifi` 加载状态
     - `launchctl print-disabled system`、`org.erhai.project-links`、`kern.erhai_cpu.all_clusters` 与 `ClashMac` 自启
     - `sysctl machdep.erhai_boot_guard` 等满 180 秒变为 `healthy` 且 `WindowServer` 正常。
8. **收尾清理**：结束 WSL2 保活进程，立即执行第 4 节清理。

### 4. 升级验证通过后必须清理历史与缓存（强制）
只要满足“平板已进入目标版本 macOS（内核与 `VERSION` 一致）+ `machdep.erhai_boot_guard` 为 `healthy` + `WindowServer` 正常”，**必须主动清理**（无需等用户提醒）：

- **必须删除**：
  - `~/erhai-macos/build-*`（整个构建输出目录，含 `bundle-android-macos`、`update-android-macos`、`desktop`、`metal`、`turnip`、`builder` 等；删除前确认新下载的 `apple/<build>` 已移入 `inputs/apple/`）。
  - `~/erhai-macos/inputs/products`（含每份约 22 GiB 的 `disk/<hash>`）与 `~/erhai-macos/inputs/compile-cache`。
  - `~/erhai-macos/inputs/prebuilt/v*` 中旧版本目录（仅保留最新 **1 份** `prebuilt/v<latest>`）。
  - `~/erhai-macos/inputs/apple/<build>/*.dmg.aea` 加密副本（仅当同目录对应的解密 `.dmg` 已通过 SHA-256 校验存在时，避免同一镜像占两份 ~13.4 GiB）。
  - 旧版 `~/erhai-macos/installer-v*`（仅保留最新 **1 份** `installer-v<latest>-win`）。
  - 旧版 `~/erhai-macos/update-work-*`、`~/erhai-macos/update-backup-*`，以及当前 `update-work-v<latest>/update-backup`（ESP 已保留 `BOOT.PREV.BIN`；目录内 `sde-gpt-backup` 等小体积原始 GPT 备份保留）。
  - 旧版/失败的 `~/erhai-macos/install-work-*`，及当前 `install-work-*` 内临时的 `boot-target.img`、`esp.sparse`、`installer-parked.img`、`nvram-init.sparse`。
  - 历史中转目录（`~/erhai-macos/*-stage*`）、`~/erhai-macos/ota-extracted` 与所有历史 `~/erhai-macos/*.log`。
  - Docker：删除已退出容器、对照 `pins/*.lock.toml` 删除未被引用的旧镜像 tag，并执行 `docker builder prune -f`（若纯走 `--prebuilt auto`，可在用户确认后一并清理历史源码编译用的 Docker 镜像、KDK/SDK 与非 `linux-image-*` `.deb`）。
- **严禁删除（永久保留）**：
  - `~/erhai-macos/private-recipe.toml`、`~/erhai-macos/wsl-transport-usbser.patch`。
  - `~/erhai-macos/android-backup-stock/`（纯净原厂 `boot_a.img`、`init_boot_a.img`、`vendor_boot_a.img` 与 `sha256sums.txt`，跨系统盘重装与恢复 Android 必备，**严禁再删**）。
  - 当前生效 `install-work-*/` 内的 `backup/`（`gpt.bin`、`backup.json`、`table.txt`）、`identity/`、`install-state.json`、`kept/`、`sensors/`，以及 `sde-gpt-backup/`。
  - `~/erhai-macos/inputs/` 下当前版本 `--prebuilt auto` 仍需要的原始输入：`apple/<current_build>`（已解密 `.dmg`、`.trustcache`、`kernelcache`、`keys/`）、`prebuilt/v<latest>`、`linux-image-6.14.0-29-generic_*.deb`（APFS helper VM 必需），以及 `tools/payload-dumper-go`。
  - 用户最新个人数据归档（如 `~/erhai-macos/tablet-data-backup-*`，仅在用户明确要求更新覆盖或删除时操作）。
- **清理后回报**：输出 `du -sh ~/erhai-macos`、`df -h /` 与 Windows 侧 `ext4.vhdx` 实际磁盘占用对比；若 `ext4.vhdx` 物理占用显著高于 WSL 内已用空间，提示执行 `wsl --shutdown` 后压缩/回收 VHDX 空间。

### 5. 升级记录归档
- **2026-12-16（`v0.10.2 -> v0.11.1`）**：
  - 基线切至 `custom/erhai-0111-dev-32g`（`deeba041` + `cherry-pick` `9833bbb1`），单测 53/53 通过；`tools/build bundle` 耗时 29m16s，`BOOT.BIN` 15411 Mach-O slices 0 缺失。
  - 处理了首次 `fastboot boot` 未挂保活掉 B 槽、LUN4 `/dev/sde` `boot_a` 置位 `slot-successful:a: yes`（`0x37 -> 0x7F`）以及 Windows `boot-hook.py` 缺 `O_NONBLOCK` 兼容问题；原地更新 3m21s 完成，清理后 WSL `/` 由 `132G` 降至 `50G`。
- **2026-12-18（`v0.11.1 -> v0.12.3`）**：
  - 基线切至 `custom/erhai-0123-dev-32g`（`94cd1370` + `da904ba1` + `39742303`），单测 60/60 通过；使用 `--update-only` 构建耗时 42m22s（XNU `ac9718fb1af6 + 159 patches`，`BOOT.BIN` 15412 slices 0 缺失）。
  - 经 `COM8` 无按键进 fastboot，原地更新耗时 3m36s（仅换 ESP `BOOT.BIN` 与 `VERSION`，`boot_a` 未动，`slot-successful:a: yes` 保持）；开机后手动 `launchctl enable` 恢复 `PerfPowerServices` / `PerfPowerServicesExtended`，定位并落地 `com.local.clashmac-autostart` 解决 `ClashMac` 跨重装丢失 `SMAppService.mainApp` BTM 自启问题。
- **2026-12-20（`v0.12.3 -> v0.13.1`，macOS 27.3 正式版 `26C62`）**：
  - 清理过期 `v0.12.x` 输入（`26C5035r`、`26A434`、`CLTools`、`debs_20260608.zip`）与旧 Docker 镜像（`gunyahvm-macos-*`）；切至 `custom/erhai-0131-dev-32g`（`9cf8c02e` + `0755a0c2` + `AGENTS.md`），补装 `zstd`，单测 60/60 通过。
  - 使用 `--prebuilt auto` 全量构建耗时 30m10s（免 Docker/Xcode/KDK，`BOOT.BIN` 15410 slices 0 缺失，`install.json` 10/10 文件校验通过），并将 `26C62` 归位保存至 `~/erhai-macos/inputs/apple/26C62/`。
  - 先对 `v0.12.3` 全量备份（`caffeinate -ims`，`10G` / `172,626` 条目）校验覆盖 `tablet-data-backup-0.12.3`；在 RAM 安装器提取并 `unhook` 还原纯净原厂三件套永久保存至 `~/erhai-macos/android-backup-stock/`；修补 `installer-v0.13.1-win/tools/installer/main.py` 的 Windows 目录 `os.open` 兼容后执行 `--keep-android-linux --execute`（29m47s，保留 Android 与 GPT，重写 macOS 并通过试启动与 `boot_a` 回读校验）。
  - 验收 `macOS 27.3 (26C62)` + `0.13.1`（`95a698c8cf78`）及 5 驱动/`WindowServer`/`erhai-boot-guard: healthy`；通过 WSL 在线过滤并剥离 96 个系统容器超大 PAX 头（最大 6.2 MiB）零报错还原 `152,937` 个个人数据与 10 个应用文件；部署 `com.local.erhai-all-clusters` 持久化 `kern.erhai_cpu.all_clusters=1`，并将 LUN4 `/dev/sde` `boot_a` 属性重设回 `0x7F`（ABL 复核 `slot-successful:a: yes`、`retry=7`）；清理 `build-v0.13.1` 后 WSL `/` 稳定在 `49G (6%)`。
  - 2026-12-21 自动巡检复核：`custom/erhai-0131-dev-32g` 已包含 `0755a0c2`、`95a698c8` 与 `2d828497`，本地工作区干净。
- **2026-12-21（`v0.13.1 -> v0.14.0`，macOS 27.3 `26C62` 无损原地升级）**：
  - 基线切至 `custom/erhai-0140-dev-32g`（`190aa67f` + `AGENTS.md` 本地提交；上游已原生吸收 `vbmeta` 交换 A/B type GUID 兼容修复），单测 63/63 通过；使用 `--prebuilt auto --update-only` 复用离线 `26C62` 构建耗时 10m51s（`BOOT.BIN` 15410 slices 0 缺失，`install.json` 6/6 校验通过，`root_code_sha256` 与 `v0.13.1` 一致）。
  - 经 `COM8` 无按键进 fastboot，由 `installer-v0.14.0-win` 执行 `update --execute`：完成 ESP（`BOOT.BIN`/`VERSION`/`UniXNU.efi`）原子替换、`boot_a` 重挂钩、180s 试启动验收、`unixnu.toml` 还原与最终 `boot_a` 刷写；最终回读重连阶段因本次 RAM installer 将 LUN0 枚举为 `/dev/sdb` 导致 `installer-device inspect` 检查 `/dev/sda` 报错退出，随即经 `COM4` 按 `/dev/disk/by-partlabel/{boot_a,macos_esp}` 全量复核 `boot_a`（`276b58c9...`）与 ESP 全部 4 文件 SHA-256 100% 匹配。
  - 在同一 RAM installer 会话动态定位 LUN4（`/dev/sde`）并将 `boot_a` GPT 属性由 `0x3f` 置回 `0x7f`（主/备各改 9 字节，备份保存于 `update-work-v0.14.0/sde-gpt-backup/`，回读与 `sgdisk --verify` 通过），ABL fastboot 实测确认 `slot-successful:a: yes`、`slot-retry-count:a: 7` 后重启进 `v0.14.0`。
  - 验收 `macOS 27.3 (26C62)` + `0.14.0`（`50e86b16f3e0`）、全部 `0.14.0` 驱动、`WindowServer`、`erhai_boot_guard: healthy`（180s）、`all_clusters=1`、`GATT MTU=512`、`PerfPowerServices` 启用及全部用户数据与设置（13 个 Dock 固定应用、`WeType`、`ClashMac`+`mihomo`、`Cindy`、Wi-Fi `201-5G`、`pmset 20/20`、免锁屏密码、5 条 TCC）无损保留；执行 §4 强制清理后 `~/erhai-macos` 由 `65G` 降至 `43G`，WSL `/` 由 `68G (8%)` 降至 `46G (5%)`。
- **2026-12-25（`v0.14.0 -> v0.15.0`，TurnipMetal 无损原地升级 + 单分支与 WSL 清理）**：
  - 将 Windows、WSL 与 GitHub `origin` 全部收束至基于 `v0.15.0`（`c5dee36f`）的单一 `main` 分支，删除全部历史 `custom/*` 与 `pr-*` 分支（本地 Windows 13 个、WSL 16 个、`origin` 远端 7 个），固化单分支 `main` 约定。
  - `test_install.py` 70/70、`test_boot_slot.py` 11/11 全通过；`--prebuilt auto --update-only` 离线复用 `26C62` 构建耗时 14m59s（`BOOT.BIN` 137.8 MB / 15411 slices 0 缺失，`install.json` 6/6 SHA-256 校验通过，`root_code_sha256` 与 `v0.14.0` 一致）。
  - 经 `COM8` 无按键进 fastboot（PowerShell 设 `WSL_UTF8=1` 消除 `wsl.exe` UTF-16LE 代理警告），先只读预览确认 `macos` 分区不写、`boot_a: unchanged`，再由 `installer-v0.15.0-win` 执行 `update --execute` 耗时 3m32s 一次成功（原子更新 ESP `BOOT.BIN`/`VERSION` 并备份 `BOOT.PREV.BIN`，`boot_slot.py` 复核 `boot_a` 已标记成功未改动 GPT，自动重启进新系统）。
  - 验收 `macOS 27.3 (26C62)` + `0.15.0`（`d4c62856fe1c`）、`TurnipMetal.bundle`、`ErhaiStatus`、`ErhaiPenCharger`/`Sm8750*`/`NativeGopDisplay`、`WindowServer`、`PerfPowerServices`、`ClashMac`+`mihomo`、`org.erhai.project-links`（exit 0）、`all_clusters=1`、`GATT MTU=512` 与满 180 秒 `machdep.erhai_boot_guard: healthy` 全通过。
  - 清理 13.4 GB 重复加密 `26C62/*.dmg.aea`、400 MB 重复/旧版 `install-work-v0.13.1/backup/{android,current}`、journal/apt 缓存及 §4 全部构建/旧版缓存（`build-v0.15.0`、`inputs/products`、`prebuilt/v0.14.0`、`installer-v0.14.0-win`、`update-work-v0.15.0/update-backup`）；清理后 `~/erhai-macos` 由 `65G` 降至 `29G`，WSL `/` 由 `68G (8%)` 降至 `32G (4%)`，Windows `ext4.vhdx` 实际占用 `63.45 GB`（逻辑 `270.55 GB`）。
