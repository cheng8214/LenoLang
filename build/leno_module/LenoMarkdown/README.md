# LenoMarkdown

**Markdown → HTML**（纯 Leno，无原生依赖）。为「在 Leno 里渲染 Markdown」提供基础能力 ——
文档站、README 预览、日志/报告渲染都不必再外挂 Python 的 `markdown` 包。

```leno
import "Markdown" as md

main() {
    print(md.to_html("## 标题\n\n正文 **加粗** 与 `代码`。\n"))
    // <h2 id="标题">标题</h2>
    // <p>正文 <strong>加粗</strong> 与 <code>代码</code>。</p>

    // 用户提交、评论、README 等不可信 Markdown：
    string user_content = "[官网](https://example.com) <script>alert(1)</script>"
    print(md.to_html_safe(user_content))

    for md.headings("# 一\n## 二") to h {
        print(_str(h.level) + " " + h.text + " → #" + h.id + "\n")
    }
}
```

## API

| 函数 | 说明 |
|---|---|
| `to_html(text)` | Markdown → HTML 片段（块级 + 行内）；**保留原始 HTML 透传与旧 URL 行为，只用于可信内容** |
| `to_html_safe(text)` | 不可信 Markdown 的固定安全策略渲染（无选项）：原始 HTML 转义、链接/图片 URL allowlist、http(s) 外链加 `rel` |
| `headings(text)` | 标题列表 `Array[Heading{level,text,id}]`，供目录/锚点用（代码块里的 `#` 不算） |
| `slug(text)` | 锚点名：小写；字母/数字/汉字/`_`/`-` 保留，其余压成 `-`；保留中文 |
| `escape(text)` | HTML 转义（`& < > "`） |
| `scan_unsupported(text)` | 扫描**本库没实现**的写法（`~~~` 围栏、引用式链接定义、下划线式标题…），返回人类可读的行号+说明。构建脚本用它把缺口打出来，避免"看着像正常文本"的静默错误 |

## 安全模式：不可信用户内容

对评论、用户简介、社区帖子等输入，使用 `to_html_safe(text)`，不要使用会透传原始 HTML 的 `to_html(text)`。
首期为固定策略，没有选项参数：

- **原始 HTML 全部转义**：块级与行内的 `<script>`、`<img onerror=...>`、`<svg onload=...>`、
  `<iframe>`、`<object>`、`<embed>`、`<form>`、`<style>`、`<meta>` 等只会成为可见文本，不会生成活标签；
  代码块、行内代码和围栏语言属性继续按各自上下文转义。
- **链接**：仅允许 `http`、`https`、`mailto` 和本站相对路径（`/...`、`./...`、`../...`、普通相对路径）。
  拒绝 `javascript:`、`vbscript:`、`data:`、`file:`、协议相对 `//host`、反斜杠变体及控制字符混淆；
  危险 URL 不生成 `href`，但保留 `<a>` 与可见文字。
- **图片**：仅允许 `http`、`https` 和本站相对路径；`mailto:` 也不允许。危险 URL 不生成 `<img>`，只保留 alt 文本。
- **外链**：绝对 http(s) 链接统一输出 `rel="noopener noreferrer nofollow ugc"`；不修改 `target`（本库原本也不输出 `target`）。
- 会保守解码 HTML 字符引用和百分号编码后再判定 scheme；最终属性仍做 HTML 转义。

**限制**：这是 Markdown 渲染器内置的固定策略，**不是完整的 HTML sanitizer**，不处理 CSS、
远程资源跟踪、钓鱼/垃圾链接、图片内容安全、URL 域名信誉或站内开放重定向；“相对路径”也不限制具体应用路由。
请根据站点需要配置 CSP（如 `script-src 'self'; object-src 'none'; base-uri 'none'; frame-ancestors 'none'`）、
`img-src`/`connect-src`、外链跳转确认或域名白名单，并在模板的正确上下文中转义。
若把结果再次放进 HTML 属性、JavaScript 或其他非 HTML 正文上下文，仍需另行转义。

## 支持范围

块级：ATX 标题（`#`..`######`，带 id）/ 段落（软换行保留、行尾两空格 → `<br>`）/
围栏代码（```` ```lang ````，语言进 `class="language-xx"`，**只认裸 ```` ``` ```` 闭合**）/
**缩进代码块**（4 空格或 tab）/ 表格（GFM，含 `:` 对齐、单元格内 `\|` 转义、
**单元格里 `` `a|b` `` 的竖线不拆格**）/ **任务列表**（`- [ ]` / `- [x]` → `<input type="checkbox" disabled>`）/
无序与有序列表（含嵌套；**紧凑**时 `<li>文字</li>`、**松散**（项间有空行）时 `<li><p>文字</p></li>`；
遵守 `sane_lists`：列表前要有空行）/ 引用（含嵌套、**懒续行**（不写 `>` 的续行仍属引用）、引用里也能放代码块）/
分隔线 / 原始 HTML 块透传。

行内：`` `code` ``（**开闭反引号等长**）/ `**粗**` / `*斜*` / `~~删除线~~` /
`[链接](url)` / `![图](src)` / `![图](src "标题")`（title 属性）/ **行内 HTML 透传**（`<br>` `<kbd>` `<sub>`…）/ `\` 转义。

## 刻意不支持

- 下划线斜体 `_x_`：Leno 代码里 `snake_case` 满地都是，误判代价远大于收益；
- 引用式链接 `[a][ref]`、脚注、定义列表、任务列表；
- `~~~` 围栏、下划线式（setext）标题 —— 用 `scan_unsupported()` 会明确报出来。

## 与 python-markdown 的关系

输出形状（`<th>` 一行一个、`<hr>` 不闭合、代码块结尾换行、行内 `<code>` 不转义引号…）
是**照它生成的 HTML 抄的**，可以直接逐字节对拍。已知差异：

| 场景 | python-markdown | 本库 |
|---|---|---|
| 引用里的围栏代码 `> ```leno` | 不认识，退化成段落 + 行内 `<code>`（文档站为此写了 `lift_blockquote_fences` 补丁） | 正常渲染成 `<pre><code>` |
| `~~删除线~~` | **不支持**，原样输出波浪线 | `<del>…</del>`（GFM 写法） |
| 围栏闭合 | 宽松：任意 ```` ``` ```` 都算闭合 ⇒ 漏写一个闭合就奇偶颠倒、整篇被吞 | 严格：只认**裸** ```` ``` ````（CommonMark）⇒ 出错只影响那一段 |

## 自测

```bat
build\leno.exe build\leno_module\LenoMarkdown\test\test_markdown.leno
```

安全模式单独运行：

```bat
build\leno.exe build\leno_module\LenoMarkdown\test\test_markdown_safe.leno
```

或随模块套件一起跑：`build\leno.exe build\leno_module\run_all_tests.leno --only LenoMarkdown`
