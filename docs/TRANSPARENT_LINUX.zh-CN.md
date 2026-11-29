# Linux 透明代理（TCP）

> 状态：**已实现并有用例**。Linux 不需要驱动：内核自己完成改道，辅助程序只负责
> 把连接送进 uvscope 的 SOCKS5 服务端。

## 做法

```
应用 connect(目标) ── nftables nat/output redirect ──> 本地中继
   本地中继 accept → getsockopt(SO_ORIGINAL_DST) 还原目标
   → SOCKS5 CONNECT 到 uvscope（规则在这里生效） → 目标
```

- `uvscope-transparent --run --socks5 HOST:PORT --uvscope-uid N`
  以 root 运行，安装一张独立的 `ip uvscope_transparent` 表：`output` 链里除回环、
  中继端口和 `--uvscope-uid` 以外的 TCP 全部 `redirect to :<relay>`；
- `--target CIDR` 可以把规则限制在一个目的地（CI 用例用它，避免影响 runner 自己的流量）；
- 退出（SIGINT/SIGTERM）时删除该表；`--remove-rules` 可手动清理；
- 启动前会先对 SOCKS5 端点做一次问候/认证探测，不可用就**拒绝接管流量**。

## 为什么 Linux 没有 Windows 的注入问题

- 没有内核驱动要分发，也没有 `WinDivertSend` 注入这一步：改道由内核 nftables 完成；
- 原始目标直接向内核要（`SO_ORIGINAL_DST`），不需要用户态维护 FlowTable；
- 循环排除用 `meta skuid`：**uvscope 必须以独立 uid 运行**（例如专用用户
  `uvscope`），这样它自己的出站不会被再次改道。若 uvscope 与中继不在同一网络
  命名空间（例如分处两个 netns），也可以不排除 uid。

## 限制

- 需要 root（安装 nftables 规则；辅助程序中继本身不需要特权）；
- 只做 TCP；UDP（QUIC、游戏、部分 DNS）需要 TUN 或 NFQUEUE + conntrack，尚未实现；
- 只支持 IPv4 目标（`ip` 表 + `SO_ORIGINAL_DST`）；IPv6 留待后续；
- macOS 不适用：透明代理必须走 Network Extension。

## 用例

```sh
sudo bash ./scripts/transparent-smoke.sh ./build/uvscope ./build/uvscope-transparent
```

脚本建立两个网络命名空间（uvscope 在 B，辅助程序与 curl 在 A，veth 互联），
限制只改道测试目标；断言：请求经代理返回 200、uvscope 会话记录到目标、停掉辅助
程序后同一请求恢复直连且不再产生新会话。CI 的 Linux 任务以 `sudo` 跑同一条命令。
