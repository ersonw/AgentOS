#ifndef AGENTOS_INSTALL_H
#define AGENTOS_INSTALL_H
/* 把 AgentOS 真正写到一块磁盘上：MBR + GRUB core.img + FAT32 分区镜像。
 * 返回 0 成功，非 0 失败（-1 参数/设备问题，-2 容量不足，-3 写失败，-4 回读校验失败）。*/
int install_to_disk(const char *target_dev, const char *assets_dir, const char *ssh_authorized_keys);
#endif
