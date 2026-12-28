# 上游跟踪与贡献流程

## 跟踪上游

定期查看 [PS5Upload 发布记录](https://github.com/phantomptr/ps5upload/releases) 和 [PS5 Web File Manager 发布记录](https://github.com/owendswang/ps5-web-file-manager/releases)。优先关注传输可靠性、文件冲突处理、日志和界面交互。

发现值得借鉴的变化时，新建一个 Issue，写明上游版本、原始链接、用户遇到的问题、预期行为和验证方式。按需求独立实现，保留来源说明。引入第三方代码前单独核对授权、署名与分发要求。

## 提交修改

1. 从主分支创建短期分支，一次处理一个具体问题。
2. 添加可重复的测试，记录异常情况和恢复方式。
3. 在 Pull Request 中说明哪些项目通过了模拟测试，哪些经过了实机验证。
4. 使用自行生成的测试文件。请勿提交个人存档、游戏资源、访问凭据、设备地址或原始调试日志。
