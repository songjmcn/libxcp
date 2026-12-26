# xcp_master README 中文化 · 实施记录

## 变更范围（纯文档，无代码改动）

| 文件 | 变更 |
| --- | --- |
| `tools/xcp_master/README.md` | 英文原版先改名为 `README_en.md`，再写入**全新中文说明**（与英文版逐节对应：构建 / 运行 / 端点推断 / 工程文件 / 可复用组件 / 交互命令 / 界面布局与键盘 / 安全与能力边界） |
| `tools/xcp_master/README_en.md` | 原英文 README 完整保留；标题下新增一行 `> Chinese version: [README.md](README.md)` |
| `README.md`（根） | 末尾详细文档链接补注「（中文说明；英文原版见 [README_en.md](tools/xcp_master/README_en.md)）」 |

## 说明

- 中文版依据改名前的英文 README 全文翻译，保留原有代码块（构建命令、命令行签名、工程文件 JSON 示例）、键位、命令名、限制边界与全部技术口径；内部链接改为中文标题锚点 `[端点推断](#端点推断)`。
- 中文版首行引用英文版：`> 本文为中文说明；英文原版见 [README_en.md](README_en.md)`。
- 行尾：`tools/xcp_master/README.md`、`README_en.md` 与根 `README.md` 均为全 CRLF，无裸 LF（新建中文版写入后已统一转换为 CRLF，与同目录既有 README 行尾习惯一致）。
- 行数：中文 README 141 行；英文 `README_en.md` 154 行（原 152 行 + 顶部语言指引 2 行）。
- 未修改任何源码、测试或构建配置；无需重新构建或跑测试。

## 验证

- `grep -n "^#" tools/xcp_master/README.md`：九个标题齐全，结构与英文版对应。
- 两份 README 的 CRLF/裸 LF 统计：中文 141/141/0、英文 154/154/0、根 README 0 裸 LF。
- `git diff --numstat`：`README.md` 5/2；`tools/xcp_master/README.md` 69/80（中英全文替换）；`README_en.md` 为新增未跟踪文件。
