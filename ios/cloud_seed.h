// 云端管线种子（手机直导 .s2arm 的款补预热种子）：实现与说明见 ios/cloud_seed.m，单测 runtime/tests/t_cloud_seed.m
#pragma once
#ifdef __OBJC__
#import <Foundation/Foundation.h>
// 表里记的下载站 ETag（第二行「# etag: …」；没有 = nil）
NSString *s2a_cloud_seed_etag(NSData *tsv);
#endif
// 下载到盘的 g/<程序号>.pso.tsv.gz → pso_cloud.tsv（表头 + 「# etag: …」（etag 空 / 含换行不写）+ 原文，缺行尾补换行），按块流式解压。
//   *bytes = 解开的原文字节数。解不开 / 截断 / 超过上限（压缩后 64 MB、解开后 1 GB）= -1，且不留 out_path
int s2a_cloud_seed_inflate(const char *gz_path, const char *out_path, const char *gid, const char *etag, long long *bytes);
// 后台取这款的云端管线种子，写 <docs>/games/<程序号>/wire/<程序号>/pso_cloud.tsv。docs = 容器 Documents；force = 0（开局）表已在时带上次的 ETag 比对、变了才重取，1（导入）总是重取。立即返回
void s2a_cloud_seed_fetch(const char *docs, const char *gid, int force);
// 等这一款在取的种子收尾（表已换好或这次不换），至多 timeout_s 秒：0 = 没有在取的了，1 = 到时还在取，-1 = 程序号不对。手机出包段 7 读种子前用（ios/onphone_pack.m）
int s2a_cloud_seed_wait(const char *gid, double timeout_s);
// 单测：因同一款已有一份在取而跳过的次数
int s2a_cloud_seed_skipped(void);
