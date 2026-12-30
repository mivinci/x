# 下一代异步 I/O 后端

2026-12-29 待办。[路线图第 5 项](xpp-roadmap.md#下一阶段)。当[大文件代理](http-performance-gaps.md)
或 [QUIC 收发](webtransport-performance-gaps.md) 的剖析指向系统调用、复制或线程交接时启动。

- [ ] 固定文件传输、HTTP 代理和 UDP 收发的消息大小、并发、在途字节及核数。
  在现有 [EventLoop](../libx/x/base/event.h) 上记录每次传输的系统调用数、复制字节、
  吞吐、CPU、P99 和峰值内存。
- [ ] 分别评估批量收发、分散读写和文件到套接字的零拷贝。明确[异步 I/O](../docs/libxpp/io/README.md)
  的缓冲区所有权，验证短读写、背压、取消与完成相撞、句柄复用和关停后的迟到完成。
- [ ] 在 Linux 比较 io_uring 与 epoll，在 Windows 比较 IOCP 与 WSAPoll。
  让相同的上层调用和契约测试运行在各后端。验证能力探测及回退，再按实测收益选默认路径。
