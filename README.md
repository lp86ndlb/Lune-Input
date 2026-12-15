<div align="center">
  <img src="icons/io.github.lp86ndlb.LuneInput.Settings.svg" width="96" height="96" alt="Lune 月牙与光标">
  <h1>Lune Input</h1>
  <p><strong>面向 Ubuntu 桌面的中文拼音输入方案</strong></p>
  <p>基于 Fcitx5 和 Rime，沿用朙月拼音的输入习惯。</p>
  <p>
    <a href="https://github.com/lp86ndlb/Lune-Input/releases/download/v0.2.0/lune-input_0.2.0-2_amd64.deb"><strong>下载 .deb</strong></a> ·
    <a href="https://github.com/lp86ndlb/Lune-Input/releases/tag/v0.2.0">v0.2.0 发布说明</a> ·
    <a href="#安装与升级">安装与升级</a> ·
    <a href="docs/guide.md">使用指南</a> ·
    <a href="#隐私与学习">隐私与学习</a> ·
    <a href="tests/README.md">输入质量评测</a>
  </p>
  <br>
  <img src="docs/candidates-hidpi.png" width="822" alt="输入 shu'ru'fa 后，第一候选为「输入法」，共显示九项候选">
  <p><sub>朙月拼音 · 横排九候选 · Catppuccin Mocha</sub></p>
</div>

Lune 优先显示与已输入音节相符的词，把长词补全和拼写纠错留给第二候选。输入集成可在本机参考光标两侧的文字，为同音字调整顺序。**个人联想训练默认关闭**。

## 输入示例

| 输入场景 | 默认行为 |
| --- | --- |
| 输入 `taixiaol` | 首选「太小了」，次选「太小了吧」。打全 `taixiaoleba` 后，「太小了吧」排到第一位。 |
| 在已有文字中补字 | 输入 `ba` 时，「太小了」后优先显示「吧」，在「请」和「门关上」之间优先显示「把」。 |
| 分段输入专业词 | 选中「手眼」后，输入 `biao`，第二候选可选「标定」。支持全拼、简拼和混拼。 |
| 纠正错序或重复按键 | 输入 `hsang` 或 `qiing` 时，按 2 将拼音改为 `shang` 或 `qing`，再选字。 |
| 误按相邻字母 | 将 `wofaxian` 中的 `f` 误按为 `d` 或 `g`，首选仍按原拼音排列。第二位出现「我发现〔邻键〕」时，按 2 直接输入「我发现」。 |
| 回到拼音中间修改 | 在 `wfaxian` 的 `w` 后放置光标，按 1 选「我」后继续选字，按 2 可直接输入「我发现」。 |
| 编辑拼音与切换语言 | ← 按音节回退，→ 逐字母前进。输入英文后轻按任一 Shift，原文上屏并切换到英文。 |

在应用列表打开 **Lune**，或通过托盘 **Lune Input → 配置…** 调整输入、标点、模糊音、候选框、词库和隐私设置。[邻键纠错和整句候选](docs/guide.md#拼写纠错)可在「输入」页分别关闭。[使用指南](docs/guide.md) 收录了按键表、专业词库导入方法和配置示例。

## 安装与升级

### Ubuntu 24.04 LTS · amd64

[**下载 Lune Input 0.2.0-2 安装包**](https://github.com/lp86ndlb/Lune-Input/releases/download/v0.2.0/lune-input_0.2.0-2_amd64.deb) · [SHA-256 校验文件](https://github.com/lp86ndlb/Lune-Input/releases/download/v0.2.0/lune-input_0.2.0-2_amd64.deb.sha256)

安装包已包含输入集成、词库、图形设置和 X11 候选框动画，无需编译。适用于运行 Ubuntu 24.04 的 64 位 Intel 和 AMD 电脑，目标桌面为 GNOME。

1. 下载安装包，在下载目录打开终端，运行下方命令。APT 会安装所需依赖。
2. 从应用列表打开 **Lune**，点击 **启用 Lune**。这一步只配置当前账号，替换已有文件前会自动[备份](docs/guide.md#备份与恢复)。
3. 注销并重新登录。切换到中州韵，输入 `shurufa`，首选应为「输入法」。再次打开 **Lune** 即可进入设置。

```bash
sudo apt install ./lune-input_0.2.0-2_amd64.deb
```

**从旧版升级**　安装新版包后，用普通用户运行 `lune-input --setup`，再注销并重新登录。

如需校验，请将安装包和同名的 `.sha256` 文件放在同一目录，在安装前执行 `sha256sum -c lune-input_0.2.0-2_amd64.deb.sha256`。

<details>
<summary>命令行启用、升级与卸载</summary>

安装后可用 `lune-input --setup` 代替图形界面的启用步骤。从源码安装迁移时，原有的菜单入口可能仍指向旧设置，请使用这条命令完成迁移。

卸载前，每个已启用的账号先以普通用户执行第一条命令，恢复启用前的配置。个人词库和学习记录会保留。所有账号恢复后，管理员执行第二条命令卸载软件包。

```bash
lune-input --remove
sudo apt remove lune-input
```

注销后重新登录，使恢复的配置生效。仅卸载系统包会保留各账号已部署的文件。如已先行卸载，可重新安装同一版本，再执行上述步骤。

</details>

### 从源码安装

<details>
<summary>基础方案与可选组件的构建命令</summary>

从 [v0.2.0 发布页](https://github.com/lp86ndlb/Lune-Input/releases/tag/v0.2.0) 下载 `Lune-Input-v0.2.0-2.tar.gz` 和同页的 `Lune-Input-v0.2.0-2.tar.gz.sha256`，在下载目录执行以下命令。

```bash
sha256sum -c Lune-Input-v0.2.0-2.tar.gz.sha256
tar -xzf Lune-Input-v0.2.0-2.tar.gz
cd Lune-Input-v0.2.0-2
```

#### 首次安装

基础方案包含朙月拼音、内置词库、九候选、圆角主题和图形设置。安装脚本会写入当前用户的 Fcitx5 分组、快捷键、外观和 Rime 方案。已有文件在被覆盖前会自动[备份](docs/guide.md#备份与恢复)。请以普通用户身份运行项目脚本。

```bash
sudo apt install fcitx5 fcitx5-rime fcitx5-chinese-addons fcitx5-config-qt \
  fcitx5-frontend-gtk3 fcitx5-frontend-gtk4 fcitx5-frontend-qt5 \
  rime-data-luna-pinyin rime-data-stroke librime-bin fonts-noto-cjk fonts-hanazono im-config \
  python3-gi gir1.2-gtk-3.0 python3-dbus python3-yaml
./scripts/install
im-config -n fcitx5
```

仅使用基础方案时，可直接注销并重新登录。首次部署会编译词库。切换到中州韵后，输入 `shurufa` 验证「输入法」是否出现在候选中。

#### 启用或升级输入集成

上表中的上下文排序、第二候选纠错和 Shift 原文上屏等功能需要输入集成。完成基础安装后，或从已有的 Lune 版本升级时，在新版源码根目录执行以下命令。安装会保留已有分组、快捷键、外观、词库选择和明确保存的学习偏好。

```bash
sudo apt install build-essential pkg-config patch xz-utils fcitx5-modules-dev \
  libfcitx5core-dev libfcitx5config-dev libfcitx5utils-dev libglib2.0-dev \
  librime-dev libgoogle-glog-dev libboost-dev libfmt-dev darts libmarisa-dev \
  libimecore-dev libime-bin libime-data libime-data-language-model libsqlite3-dev libxcb1-dev
./scripts/build-integration
./scripts/install --upgrade-integration
```

构建脚本会下载并校验 Ubuntu 的上游源码。已有源码包时可使用 `./scripts/build-integration --archive /path/to/fcitx5-rime_5.1.4.orig.tar.xz`。首次安装后注销并重新登录。已在使用 Fcitx5 时，重启输入法并在「中州韵」菜单中选择「重新部署」。

</details>

### 组件兼容性

| 组件 | 适用环境 | 说明 |
| --- | --- | --- |
| 输入集成 | `fcitx5-rime 5.1.4-2build2` | 提供上下文候选、纠错、符号、个人学习与托盘菜单。 |
| [候选框动画](docs/guide.md#候选框动画) | X11 · `fcitx5 5.1.7-1build3` | 可选。仅在宽度变化明显时过渡右边框，文字按原始字宽绘制。 |

两个组件均会检查系统插件。若软件包升级后不再匹配，会使用发行版自带的对应插件。Wayland 下使用系统候选界面。

## 隐私与学习

| 功能 | 默认状态 | 数据处理 |
| --- | --- | --- |
| 根据前后文联想 | 开启 | 在本机参考光标两侧各最多四个相邻汉字。浏览器可通过桌面辅助功能接口提供当前输入框的上下文。 |
| 学习个人连续选词习惯 | **关闭** | 手动开启后，在本机记录连续选词与改选反馈。关闭后暂停记录和使用，已有记录可以在「隐私」页删除。 |
| Rime 用户词库 | 开启 | 独立保存自造词和用户词频。可在「隐私」页备份并清空。 |

需要个人学习时，在 **Lune → 输入** 中打开「根据前后文联想」和「学习个人连续选词习惯」，点击「应用」。旧版中未明确保存学习选项的安装升级后默认关闭。个人记录不随发行包分发。

处理敏感内容时，可在托盘开启「临时无痕」，或在「隐私」中排除指定应用。无痕模式暂停读取上下文、个人学习和 Rime 用户词库读写。浏览器隐私窗口的自动识别受桌面环境限制，详见[隐私控制](docs/guide.md#隐私控制)。

## 验证与反馈

从本仓库构建安装包，参见 [Debian 打包与验证](packaging/README.md)。

[输入质量评测](tests/README.md) 在隔离的桌面和临时用户目录中回放固定语料，记录前两位命中、按键数、改选和候选框位移。可在 [Issues](https://github.com/lp86ndlb/Lune-Input/issues) 提交系统版本、应用名称、示例拼音和预期候选。请使用虚构文本复现，并移除个人词库、学习记录及截图中的敏感信息。

## 来源与致谢

| 上游项目 | Lune 使用的部分 |
| --- | --- |
| [Fcitx5](https://github.com/fcitx/fcitx5) 与 [fcitx5-rime](https://github.com/fcitx/fcitx5-rime) | 桌面输入框架、Rime 前端及 Classic UI。仓库中的 X11 补丁基于 5.1.7。 |
| [libime](https://github.com/fcitx/libime) | 使用系统安装的中文语言模型为上下文搭配评分 |
| [Rime](https://github.com/rime/librime)、[朙月拼音](https://github.com/rime/rime-luna-pinyin) 与 [八股文](https://github.com/rime/rime-essay) | 输入引擎、简体拼音方案及 `essay.txt` 词频数据 |
| [雾凇拼音](https://github.com/iDvel/rime-ice) | 英文词库、融合拼音方案、中英词表和长词前缀的数据来源。英文词库文件头保留了原始来源。 |
| [THUOCL](https://github.com/thunlp/THUOCL) | 清华大学开放中文词库中的 IT 词表 |
| [Catppuccin for Fcitx5](https://github.com/catppuccin/fcitx5) | Mocha Mauve 配色与主题资源，Lune 调整了候选框和高亮项的圆角 |

各上游项目的许可与署名见 [licenses/](licenses/)。

<p align="center">
  <img src="docs/moon-rabbit.svg" width="420" alt="月兔轻按键盘">
</p>
