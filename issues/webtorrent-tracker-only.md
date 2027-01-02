# WebTorrent 磁力链接在元数据校验后断开

> 2027-01-02 已修复。显式选择 `xBtDiscovery_TrackerOnly` 和校验后发现 `private=1` 的磁力链接均已复测。

## 现象与原因

WebSocket Tracker 已完成信令，双方已打开 DataChannel 并通过 Peer Wire 交换元数据。
下载端得到了文件表，连接数却从 1 降到 0，收不到文件块。只有这一条通道时，下载会一直等待。

[`btMetadataDone`](../libx/x/bt/extension.c) 安装元数据后会根据发现策略调用
[`btDiscoveryPrivate`](../libx/x/bt/discovery.c)。原来的筛选条件要求对端地址出现在
Tracker 返回的 IP 候选中。WebSocket Tracker 协商的通道由宿主直接绑定到种子，
没有对应的 IP 候选，因此也被清退。

## 修复

[`xBtAttach`](../libx/x/bt/peer.c) 在连接上记录 Tracker 来源。
`btTrackerAllows` 在策略切换和入站握手时统一判断。直接绑定的通道必须属于当前种子，
其余连接按带有 `BT_TRACKER` 来源的地址匹配。`xBtAccept` 同样支持 WebRTC，
传输类型本身无法证明来源。握手仍需确认信息哈希，私有 Tracker 失败时仍会清理旧连接。
宿主契约见 [C API](../libx/x/bt/bt.h)。

## 复现与验证

用[双端内存宿主](../libx/x/bt/session_test.cpp)启动做种端和磁力下载端，模拟 WebSocket
Tracker 响应，在下载端完成元数据校验前后检查同一个连接 ID。修复前该 ID 从 3 变成了 0。

```sh
cmake --build build --target xbt_test xbt_host_test -j 4
./build/libx/x/bt/xbt_test --filter='WebTorrentMagnet.*' --repeat=100 --fail-fast
ctest --test-dir build -R '^(xbt_test|xbt_host_test)$' --no-tests=error --output-on-failure
```

- `xBtDiscovery_TrackerOnly` 配合公开元数据、`xBtDiscovery_Auto` 配合私有元数据，
  两例均沿原通道完成下载，文件逐字节一致。
- 同样使用 WebRTC，经 `xBtAccept` 接入的未列名连接在发现私有标志后被清退，文件块接收量为零。
- macOS 和 Linux 的 C++11、C++20 构建均通过上述三例。macOS 的 ASan/UBSan 与 TSan
  构建分别重复 25 轮通过。

另用本地 `bittorrent-tracker` 11.2.5 提供 WSS 信令。两个独立的 xpp 进程通过 WebRTC
传输 1,048,699 字节，下载端仅持有磁力链接。上述两种保留通道的情形以及默认策略下的公开种子
均成功发布，双方文件及 SHA-256 一致。另用 `xpp_bt_download MAGNET DIRECTORY --webtorrent`
下载私有种子，验证了[命令行示例](../libxpp/examples/bt_download.cpp)。
公共 Tracker 的联调在 TLS 建连阶段中断，尚未验证公网传输。
