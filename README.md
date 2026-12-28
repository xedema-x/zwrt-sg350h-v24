# zwrt-sg350h-v24

STAR SG350H（中兴 ZX279133 平台）ZWRT 固件 v24 编译仓库。源码来自开源项目 [fxfall/ZWRT](https://github.com/fxfall/ZWRT)，本仓库只存放**配置与定制文件**，不包含源码副本。

## 目录

```
.github/workflows/build-zwrt.yml   GitHub Actions 编译流程
files/                             对齐文件（由工作流自动固化带回仓库）
  v24.config             v24 基线配置（310 KB）
  ZWRT-changes.patch     源码改动补丁（16 个文件）
  hunan.m3u              湖南 IPTV 频道表（231 个，含 湖南卫视4K 50FPS）
  v24-luci.zmesh         LuCI zmesh 页面脚本
  40_dhcp.js             总览页 DHCP 状态组件
.build-trigger                     提交此文件即触发一次编译
```

首次运行时工作流会从备份源拉取上述对齐文件并自动提交回仓库，之后完全自包含。

## 怎么跑

1. 仓库页 **Actions** → **Build ZWRT v24 (STAR SG350H)** → **Run workflow**
2. 可调两个输入：`zwrt_ref`（基线 commit，默认 `7de14a2`）、`jobs`（并行数，默认 4）
3. 跑完在本次 run 底部下载产物 `zwrt-v24-star_sg350h`（含 `.bin` 与 `sha256sums.txt`）

也可以直接修改 `.build-trigger` 提交一次，等效于手动触发。

## 配置要点

- 目标：`CONFIG_TARGET_zte_zx279133_DEVICE_star_sg350h=y`，含 initramfs
- 移除：UPnP、DDNS、Cloudflare（cloudflared + LuCI）、portal-bitrate、WireGuard 界面与用户态
- 保留：`kmod-wireguard`（`kmod-zte-fnoffload` 硬加速依赖）、homeproxy（含中文包）、proxy、sing-box-tiny、ucode-mod-digest、acme、socat、ps5web、node、px5g、libminiupnpc、zmesh、zte-iptv 三件套
- `target/linux/zte/image/Config.in` 中两条 wireguard `select` 已在工作流里注释掉，否则 defconfig 会把它们拉回来

## 安全说明

仓库内五个对齐文件已逐项扫描：无私钥、无口令、无 token、无 API key。`ZWRT-changes.patch` 中只有一行 `INSTALL_CONF ./files/zte_node_ed25519` 的安装规则，真正的密钥文件内容不在本仓库内。m3u 内只有私网地址（`192.168.31.1`）与组播地址。

## 注意

- 产物只用于手动刷机，本仓库不包含任何自动刷机步骤
- 构建使用 `ubuntu-22.04` runner，单次超时 350 分钟
- `dl/` 目录用 `actions/cache` 缓存，提升重复构建速度
