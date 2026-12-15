# Debian 安装包

安装方法见 [README](../README.md#安装与升级)。以下步骤面向维护者，使用 Ubuntu 24.04 LTS amd64 和本目录所在的源码版本。请使用发布页的 `Lune-Input-v0.2.0-2.tar.gz`。原始 `v0.2.0` 标签早于 Debian 打包脚本。

## 构建

先安装 [基础运行依赖和输入集成的构建依赖](../README.md#从源码安装)，再安装 [Classic UI 构建依赖](../docs/guide.md#候选框动画)。只需执行依赖安装命令。构建和测试均不需要部署到当前账号。

在仓库根目录执行以下命令。

```bash
sudo apt install dpkg-dev binutils xz-utils python3-yaml desktop-file-utils
./scripts/build-integration
./scripts/build-renderer
./scripts/build-deb
(cd dist && sha256sum -c lune-input_0.2.0-2_amd64.deb.sha256)
./tests/check-deb
```

两个构建脚本均接受 `--archive`，会核对上游源码与系统插件的 SHA-256。默认使用当前系统的 libime 公共词库和中文模型生成索引。打包脚本从 [changelog](changelog) 取版本和时间戳，使用明确列出的资源，检查个人训练开关和构建路径，再根据 ELF 依赖生成运行库清单。输出目录默认为 `dist/`。

## 验证与恢复

`tests/check-deb` 以普通用户运行 APT 安装模拟，在隔离的 dpkg 根目录内安装、重装并清除软件包。依赖已安装时，它还会在临时 HOME 中模拟输入法选择、部署 Rime 并验证备份与恢复。输出含 `SKIPPED` 时需补齐依赖后复测。输入质量和无痕模式另见[专项回归](../tests/README.md#专项回归)。

系统包不运行修改用户目录的维护脚本。用户首次启用时，`lune-input` 调用与源码安装相同的文件复制逻辑，将插件和配置部署到当前账号。原文件与恢复清单位于 `$XDG_STATE_HOME/lune-input/`，默认目录为 `~/.local/state/lune-input/`。请保留备份，直到完成恢复。

`lune-input --remove` 按清单还原首次启用前的文件，对启用后修改的配置额外备份。已另行切换输入法时保留新的 `.xinputrc`。恢复操作不删除 Rime 用户数据库、导入词库或个人联想记录。
