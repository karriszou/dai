# Dai 编译器 — 交接文档

> 面向接手的下一位工程师/代理。读完本文即可开始工作。
> 仓库根目录：`c:\Users\karris\Desktop\dai`

---

## 1. 项目是什么

Dai 是用 C++（LLVM C API）实现的 **Jai 语言编译器**。

| 目录 | 内容 |
| --- | --- |
| `src/` | 编译器本体（lexer/parser/sema/codegen/interpret） |
| `modules/` | Jai 标准库移植（Basic、String、UI、X11、Testing 等） |
| `pass/` | 上游 Jai 的应通过用例（49 个） |
| `examples/` | 示例程序（editor、game 等；`main.jai` 共 38 个） |
| `jacket/` | 参考实现/工具（jaic 的行为是语义基准） |

**长期约束**

- 回复用中文；**代码注释用 ASCII 英文**。
- 只做必要改动，不重构无关代码，不引入过度设计。
- 不留下调试打印、探针文件、临时可执行文件（`_probe_*` 一律删除）。
- 修改 sema/codegen 后必须跑全量回归（见第 5 节）。

---

## 2. 构建与常用命令

```powershell
# 先杀死旧进程，否则链接会报 LNK1104（build/dai.exe 被占用）
Get-Process dai -ErrorAction SilentlyContinue | Stop-Process -Force
& .\build.bat                       # 生成 build\dai.exe

& .\build\dai.exe -check .\pass\6.5.jai        # 只做语义检查
& .\build\dai.exe -exe .\build\app.exe .\pass\6.5.jai   # 生成可执行文件
& .\build\dai.exe -emit-ir .\pass\6.5.jai      # 输出 LLVM IR
```

- `-exe` 裸名字会写到当前目录；带路径/扩展名按给定路径写。
- **GUI 示例依赖 `SDL2.dll`**：把 exe 构建到 `examples/editor\` 下再从该目录运行，否则退出码 `-1073741515`（0xC0000135，找不到 DLL）。

### 调试开关（全部 stderr、需显式设置环境变量）

`DAI_DEBUG_OL`（重载解析）、`DAI_DEBUG_PROC`、`DAI_DEBUG_STAGE`、`DAI_DEBUG_STRUCT`、`DAI_DEBUG_ENUM`、`DAI_DEBUG_SCOPE`、`DAI_DEBUG_PHASE`。

例：

```powershell
$env:DAI_DEBUG_OL='1'; & .\build\dai.exe -check .\pass\6.5.jai; Remove-Item Env:DAI_DEBUG_OL
```

---

## 3. 最近完成的工作（当前代码状态）

以下改动均已合入当前工作区并验证，请勿回退。

### 3.1 `pass/6.5.jai`、`pass/6.6.jai` 修复

`6.5` 是 `using #as` trait 参数 + 裸参数化 struct；`6.6` 是 `#insert #run` 特化 + 编译期 `print`。

关键实现点（`src/sema.cpp`）：

- `resolveType`：签名中裸模板名被 `bindBareTemplate` 改写成 `Trait($T, $func)`；未绑定的 `$` 占位符视为泛型使用，不再立即实例化（约 L2088）。
- `sameTemplateFamily`：允许「裸模板 vs 实例」视为同族（约 L17280）。
- `resolvePolyCall`：新增 `receiverOf`，可从实参 struct 的 `using #as` 字段找到接收者实例（约 L14871）；`structSubstitutes` 只对 `using` 形参做名字替换，避免与局部声明冲突。
- `instantiateParamArray`：支持 `polyValueBindings`，`thing.func` 可取得编译期过程值；类型位置写法的过程名（`TypeOfExpr`）按值归一化（约 L11264）。
- 局部常量 `func :: thing.func;` 允许持有过程值（约 L8773）。
- `canAssign`：指针 `using` 字段转换支持 `*Trait(inst) → *Object`，并会解析尚未落盘的 `field.typeExpr`（约 L17350）。
- `isLValue`：`cast(*T) x` 视为左值（约 L17762）。
- `codegen.cpp` `convert`：指针 `#as` 关系生成地址偏移（正向 `+offset`、反向 `-offset`），约 L1386。
- `interpret.cpp`：编译期单值 `print(x)` 直接格式化（约 L2373）。

### 3.2 编辑器文本区空白（已修）

**根因**：`#expand` 宏体里的 `defer` 被延迟到外层过程结束才执行，导致 `for row(...) { ... }` 的容器未及时关闭，后续控件被塞进标签栏那一行，文本编辑器分到 `0` 宽度（报 `zero-size rect`）。

**修复**：`Sema::expandStmtAt`（约 L7042）中，若展开出的语句（递归）包含 `defer`，把它们包进一个 `scoped = true` 的 `BlockStmt`，使 `defer` 在展开结束时执行。

### 3.3 `#scope_file` 全局变量遮蔽（已修）

`modules/internal/runtime/output-lock/module.jai` 的 `#scope_file state: s32;` 之前进入共享全局作用域，遮蔽 UI 模块的 `state` 过程。

- `ast.h`：`VarDecl` 增加 `isFileScoped`。
- `parser.cpp`：解析全局变量时写入 `fileScope_`。
- `sema.cpp` `checkGlobals`（约 L6354）：文件级全局只通过 `recordFileSymbol` 注册到所属文件，不再 `declare` 到共享作用域。

### 3.4 `type_info(*Test)` 与 lvalue cast（已修）

- `TypeInfoExpr` 增加 `UnaryExpr` 分支：指针型表达式即被反射类型（约 L10360）。
- `isLValue` 支持 `cast(*T) x`，修复 `Testing/shrink.jai` 的 `(cast(*[] u8) destination).data = target;`。

---

## 4. 当前基线（最近一次全量验证结果）

- `pass/*.jai -check`：49/49 通过。
- `examples/**/main.jai -check`：38/38 通过。
- `examples/editor/main.jai`：构建通过（运行需用户在真实窗口验证）。
- `modules/Extensions/UI/tests/layout.jai`：构建通过，运行退出码 0（Testing 只在失败时输出）。

---

## 5. 回归验证清单（每次改 sema/codegen 后执行）

```powershell
Get-Process dai -ErrorAction SilentlyContinue | Stop-Process -Force
& .\build.bat

$fail=@()
Get-ChildItem .\pass\*.jai | ForEach-Object {
  & .\build\dai.exe -check $_.FullName > $null 2>&1
  if ($LASTEXITCODE -ne 0) { $fail += $_.Name }
}
Get-ChildItem .\examples -Recurse -Filter main.jai | ForEach-Object {
  & .\build\dai.exe -check $_.FullName > $null 2>&1
  if ($LASTEXITCODE -ne 0) { $fail += $_.FullName }
}
"FAILED=$($fail -join ',')"

& .\build\dai.exe -exe .\examples\editor\main.exe .\examples\editor\main.jai
& .\build\dai.exe -exe .\examples\editor\_lt.exe .\modules\Extensions\UI\tests\layout.jai
& .\examples\editor\_lt.exe; "UI_RUN=$LASTEXITCODE"
Remove-Item .\examples\editor\_lt.exe -Force
```

期望：`FAILED=` 为空，`UI_RUN=0`。

---

## 6. 已知问题 / 可接手的下一步

1. **诊断位置错乱**：在模块过程（尤其多态实例、懒检查）里出错时，报错会显示调用方文件/行号。例：`Testing/shrink.jai` 的错误曾被报成 `layout.jai:62:44`（空白行）。根因是检查模块过程时 `currentFile_` 仍是调用方文件。
2. **`#scope_file` 只处理了全局变量**，常量（`NAME :: ...`）仍会进入共享作用域；如需完整语义可同样处理。
3. **Type_Info 描述符覆盖不全**：`Basic.type_to_string` / `Basic.get_field` 依赖完整运行时描述符；Dai 尚未为所有类型生成完整信息（历史上因此保留了这几个编译期内建）。相关用户反馈：`type_to_string(type_info(Point))` 崩溃、`get_field` 偏移为 0。
4. **UI 其它测试**（`modules/Extensions/UI/tests/` 下除 `layout.jai` 外）可能暴露更多编译器缺口，可作为后续用例来源。
5. **GUI 行为需人工验证**：headless 布局测试通过不代表真实窗口渲染完全正确。

---

## 7. 工作方式建议

- **先最小复现**：把探针放在 `examples/editor/`（模块导入与 SDL2.dll 都能就地工作），命名 `_probe_*.jai`，结束立即删除 `.jai` 与 `.exe`。
- **快速定位**：`-check` + `DAI_DEBUG_*`；重载问题先看 `DAI_DEBUG_OL`，流程问题看 `DAI_DEBUG_PROC/STAGE`。
- **语义基准**：拿不准 Jai 行为时，以 `jacket/`（jaic）与上游 `pass/` 用例为准。
- **改动范围**：优先单点最小修复；每处修改后重建并跑第 5 节清单。
- **收尾**：确认 `grep` 无新增调试输出、无 `_probe*`、无临时 exe；不要提交 `build/` 产物。
