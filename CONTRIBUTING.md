# 上游跟踪与贡献流程

## 跟踪上游

定期查看 [PS5Upload 发布记录](https://github.com/phantomptr/ps5upload/releases) 和 [PS5 Web File Manager 发布记录](https://github.com/owendswang/ps5-web-file-manager/releases)。优先关注传输可靠性、文件冲突处理、日志和界面交互。

发现值得借鉴的变化时，新建一个 Issue，写明上游版本、原始链接、用户遇到的问题、预期行为和验证方式。按需求独立实现，保留来源说明。引入第三方代码前单独核对授权、署名与分发要求。

## v0.5.0 的接口与测试

PS5 Link 对 Skill 只暴露一个业务端口。新增功能时，将平台差异放在主机端。不得给 Skill 增加第二个服务入口、远程命令执行或备用客户端。主机本地接口调整时，把版本、预期响应和不确定结果的处理补入测试。完整步骤见源仓库的 `docs/design.md`。

上游变化可参考 [ShadowMount+](https://github.com/AldySan/ShadowMountPlus/releases) 和 [Payload Manager](https://github.com/itsPLK/ps5-payload-manager/releases)。分别记录版本、用户可见效果、兼容范围和可重复的验证方法。请保持 PS5Upload 为设计参考，禁止把其进程、安装目录或凭据作为运行条件。

## 提交修改

1. 从主分支创建短期分支，一次处理一个具体问题。
2. 添加可重复的测试，记录异常情况和恢复方式。
3. 在 Pull Request 中说明哪些项目通过了模拟测试，哪些经过了实机验证。
4. 使用自行生成的测试文件。请勿提交个人存档、游戏资源、访问凭据、设备地址或原始调试日志。

外观改动必须测试多副本、旧客户端隔离、失败回退、手动还原和原文件变化。使用合成图片。应用测试使用不能执行的本地样本。不得将主机的普通应用登记清单、个人图片或游戏元数据放入仓库。
