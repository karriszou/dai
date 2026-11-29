# Jai 语言特性与语法详解

> **文档定位**：面向 Dai 编译器实现者的 Jai 语言参考。目标是把 Jai 的语法形式、语义规则、编译期行为、边界情况与常见坑整理成可查阅的手册，而不是教程。
>
> **材料来源**
> - `book/`：Ivo Balbaert《The Way to Jai》全部章节（00A–65A，共 60 篇 Markdown）。
> - Jai Community Library Wiki：`Getting Started`、`Advanced`、`Metaprogramming`、`Modules and Libraries`（以下称 **Wiki**）。
> - 抓取/整理日期：2026-11-14。
>
> **权威性与冲突处理**
> 1. Wiki 与 book 冲突时，**以 Wiki 为准**。
> 2. Wiki 未覆盖、book 有明确示例的，以 book 为准。
> 3. 两者都未覆盖或表述含糊的，标注「未验证」，不臆造语义。
> 4. book 自身的编号错误、示例与输出不一致、前后矛盾，集中收录在第 23 章。
>
> **阅读约定**
> - 代码块中的示例保留 Jai 原始语法，省略的 `#import` 会在正文说明。
> - 「【语言】」= 编译器/语法层特性；「【Preload】」= 编译器隐式加载的 Preload 模块；「【库】」= 需要 `#import` 的标准库或第三方模块。
> - `int` 在 Jai 中是 `s64` 的别名，`float` 是 `float32` 的别名。

---

## 目录

- [0. Jai 是什么](#0-jai-是什么)
- [1. 词法与源文件结构](#1-词法与源文件结构)
- [2. 变量、常量与声明](#2-变量常量与声明)
- [3. 类型系统总览](#3-类型系统总览)
- [4. 字面量](#4-字面量)
- [5. 运算符与表达式](#5-运算符与表达式)
- [6. 语句与控制流](#6-语句与控制流)
- [7. 过程](#7-过程)
- [8. 结构体、联合与枚举](#8-结构体联合与枚举)
- [9. 数组、字符串与视图](#9-数组字符串与视图)
- [10. 指针与内存管理](#10-指针与内存管理)
- [11. 模块、作用域与导入](#11-模块作用域与导入)
- [12. 多态](#12-多态)
- [13. 运算符重载](#13-运算符重载)
- [14. Context 与临时存储](#14-context-与临时存储)
- [15. 元编程](#15-元编程)
- [16. 编译期指令总表](#16-编译期指令总表)
- [17. 内联汇编](#17-内联汇编)
- [18. C/C++ 互操作](#18-cc-互操作)
- [19. 集成构建系统](#19-集成构建系统)
- [20. 线程与进程](#20-线程与进程)
- [21. 调试、断言与测试](#21-调试断言与测试)
- [22. 标准库模块速览](#22-标准库模块速览)
- [23. book 与 Wiki 冲突及书中疑误](#23-book-与-wiki-冲突及书中疑误)
- [24. 与 Dai 编译器的对照（2026-11-21 实测快照）](#24-与-dai-编译器的对照2026-11-21-实测快照)
- [附录 A. 语法速查表](#附录-a-语法速查表)
- [附录 B. 术语表](#附录-b-术语表)
- [附录 C. 参考来源](#附录-c-参考来源)

---

## 0. Jai 是什么

### 0.1 设计定位

Jai 是 Jonathan Blow 为游戏与高性能软件设计的系统级语言，核心取舍：

- **编译期执行一切**：编译器内置字节码解释器，`#run` 可以在编译期运行任意用户代码（不能做 FFI）。
- **无 GC、手动内存管理**：默认分配器挂在 `Context` 上，另有线性临时存储 `temp`。
- **数据与代码都可反射**：`Type_Info`、`Code`、AST 操作、宏展开都是语言一等能力。
- **没有头文件/前向声明**：编译器多趟处理，声明顺序无关（局部过程例外）。
- **没有类与继承**：用 `struct` + `using` 组合 + `#as` 隐式上转模拟。
- **没有异常、没有 RAII**：用 `defer` 做清理。
- **没有引用类型**：只有值、指针和数组视图。
- **单一编译单元模型**：最终链接成一个可执行文件；导入模块总是从源码完整重编。

### 0.2 编译流水线

```
源码 → 词法/语法 → AST → 类型检查/语义分析 → 字节码（用于编译期执行）
                                              ├→ LLVM IR → 目标文件 → 链接
                                              └→ x64 后端（快速、不做优化）
```

- 默认后端是 LLVM；`-x64` 使用自研后端，编译快但不优化。
- 支持平台：Windows x64、Linux x64、macOS x64（book 另提到有限 Switch 支持）。
- 中间产物放在隐藏目录 `.build`（`.obj`、`.lib`、生成的字符串等）。
- 编译器默认**遇到第一个错误就停止**，修完后可能暴露下一个错误。

### 0.3 程序入口

```jai
#import "Basic";

main :: () {
    print("Hello, World!\n");
}
```

- 入口过程名固定为 `main`，签名 `main :: ()`；写成 `main () :: {}` 不合法。
- `::` 表示常量绑定，过程也是常量。
- 没有 `->` 表示不返回值；也可以显式写 `-> void`，语义不同（见 7.1）。
- 真正的系统入口在 `Runtime_Support.jai`：`__system_entry_point` 被 `#program_export "main"` 导出为 C 的 `main`，内部调用 `__jai_runtime_init`，再用 `push_context first_thread_context { __program_main(); }` 进入用户 `main`（Dai 的入口实现不同，见 24.1）。
- 空文件编译报：`Error: No program entry point was found. (The designated entry point name is 'main'.)`

### 0.4 编译期与运行期

Jai 的很多语法在**编译期**求值，理解这一点是理解全语言的关键：

| 能力 | 编译期 | 运行期 |
|---|---|---|
| `#run` 代码块/表达式 | ✅ | ❌ |
| `#if` / `#ifx` | ✅ | ❌（运行期用 `if` / `ifx`） |
| `#insert` 代码/字符串 | ✅ | ❌ |
| 宏 `#expand` | ✅ 展开 | ❌ |
| `#assert` | ✅ | ❌（运行期用 `assert`） |
| `#compile_time` | `true` | `false`（不能当常量用） |
| `#type_info` / `type_info` | ✅ | 部分保留在可执行文件中 |
| 普通 `assert` | 可在 `#run` 中执行 | ✅ |

### 0.5 十个关键认知

在进入语法细节前，先建立这十个模型，能避免大部分误解：

1. **`::` 是编译期常量，`:=` 是运行期变量**。`main` 之所以用 `::`，因为过程是常量。
2. **编译期可以执行任意代码**。`#run` 不是宏替换，而是真的在编译器里跑一个字节码程序。
3. **类型是值**。`Type`、`Code`、`Type_Info` 都能存变量、传参、比较、反射。
4. **没有类**。用 `struct` + `using` 组合 + `#as` 隐式上转模拟继承，没有虚表。
5. **数组有三种**：`[N]T` 拥有内存，`[]T` 是视图，`[..]T` 是可增长堆数组；字符串是 `[]u8` 视图。
6. **每个线程一个 Context**。分配器、日志、临时存储、栈回溯都挂在它上面。
7. **多态是编译期特化**，不是运行期泛型；每种类型组合生成一份代码。
8. **宏是最后手段**。`#expand` 难读难调试；优先用多态过程、`#insert`、`for_expansion`。
9. **`defer` 不是 RAII**。它按作用域 LIFO 执行，循环里每次迭代都会执行。
10. **没有异常**。错误靠返回 bool/枚举 + `assert`，资源靠 `defer`。

---

## 1. 词法与源文件结构

### 1.1 语句与分号

- 每条语句以 `;` 结束；一个语句通常占一行，但不强制。
- 代码块用 `{ }`。
- 语句和声明可以交错出现在**数据作用域**（文件顶层）中，顺序不影响解析（见 11 章）。

### 1.2 注释

```jai
// 单行注释

/*
   多行块注释
*/
```

> 说明：book 只正式演示了 `//` 与 `/* */`；块注释是否可以嵌套，book 与 Wiki 均未给出明确规则，本文不臆断。

### 1.3 标识符

- 常规标识符：字母、数字、下划线，不能以数字开头。
- **标识符内可以插入 `\` 加若干空格**，仅用于对齐，编译器忽略：

```jai
current_time: float64;
last\  _time: float64;   // 实际名字是 last_time

hel\ lo := 5;
print("%\n", hello);     // => 5
```

- 该特性会让按名字搜索变困难，book 建议少用。

### 1.4 命名约定（非强制）

- 过程/变量/宏：`snake_case`，如 `birth_date`、`is_constant`。
- 类型/模块：`Capitalized_Snake_Case`，如 `Entity`、`Enemy_Entity`、`Command_Line`；内建类型小写。
- 常量/枚举成员：全大写，如 `MASS_EARTH`、`.SOUTH`。
- 字段前加 `_` 只是「请勿外部访问」的约定，编译器不强制；Jai 没有真正的私有字段。

### 1.5 关键字与特殊记号

语言层关键字（非完整列表，按用途分组）：

| 分组 | 记号 |
|---|---|
| 声明 | `struct`、`union`、`enum`、`enum_flags`、`operator` |
| 控制流 | `if`、`else`、`then`、`while`、`for`、`break`、`continue`、`return`、`case`、`remove` |
| 作用/上下文 | `using`、`push_context`、`defer` |
| 类型/转换 | `cast`、`xx`、`inline`、`no_inline` |
| 字面量/值 | `true`、`false`、`null`、`---` |
| 隐式循环变量 | `it`、`it_index`（只在特定 `for` 中出现） |

- **没有 `goto`**。
- 以 `#` 开头的是**编译期指令**，不是普通关键字（完整列表见第 16 章）。
- 以 `.` 开头的是**推断字面量**：`.Member`（枚举）、`.{...}`（结构体/数组字面量）、`.{}`（默认值）。
- `$` 前缀表示编译期多态参数；`..` 表示变参或展开；`$$` 表示可选烘焙参数。

### 1.6 源文件与项目结构

- 主文件通常叫 `main.jai`，包含 `main`。
- 一个模块可以是：
  - 单个 `.jai` 文件（如 `Random.jai`），或
  - 一个同名文件夹 + 其中的 `module.jai`（`module.jai` 常用 `#load` 汇总其他文件）。
- 典型项目结构：

```
project_name/
  run/            # 可执行文件与运行期数据
  src/            # main.jai 与其他源文件
  build.jai       # 用 Jai 写的构建脚本
```

- `#import` 与 `#load` 建议放文件顶部；`main` 建议放主文件底部。
- `.jai` 只是约定，不是强制的扩展名（book 用 `mini.txt` 验证过编译器仍可编译）。

---

## 2. 变量、常量与声明

### 2.1 四种基本声明形式

| 形式 | 示例 | 语义 |
|---|---|---|
| 常量（推断类型） | `MASS_EARTH :: 5.97219e24;` | 编译期常量，类型 `float32` |
| 常量（显式类型） | `MASS_EARTH0 : float : 5.97219e24;` | 编译期常量，指定类型 |
| 变量（显式类型 + 初值） | `counter : int = 100;` | 运行期变量 |
| 变量（仅类型） | `counter2 : int;` | 默认零值 |
| 变量（仅初值，推断） | `counter3 := 100;` | 运行期变量，类型 `s64` |
| 变量（不初始化） | `counter4 : int = ---;` | 不写零值，内容不确定 |

口诀：

- `::` = 编译期赋值（常量）；
- `:=` = 运行期赋值 + 类型推断（变量）；
- `: 类型 : 值` = 带类型的常量；
- `: 类型 = 值` = 带类型的变量；
- `= ---` = 显式不初始化。

### 2.2 默认零值

不写初值时，变量按类型取零值：

| 类型 | 零值 |
|---|---|
| 整数 | `0` |
| 浮点 | `0` |
| `bool` | `false` |
| `string` | `""`（`count = 0`, `data = null`） |
| 指针 | `null` |
| 数组 | 每个元素零值 |
| 结构体 | 每个字段零值/字段默认值 |
| 枚举 | 第一个成员的值（通常是 0） |

这与 C 的「未初始化变量内容随机」不同；Jai 默认清零是刻意的安全设计。

### 2.3 `---` 未初始化

```jai
average : float = ---;
v: Vector2 = ---;       // 结构体所有字段不初始化
arr: [10]Vec2 = ---;    // 数组元素不初始化
```

- 用于明确表示「我稍后会赋值」，跳过清零开销。
- 读未初始化值是未定义行为；book 示例通常打印出 `0`，但不能依赖。
- 结构体字段也可以单独标注 `= ---`。

### 2.4 多重声明与多重赋值

```jai
n2, m2 : u8 = 12, 13;     // 声明 + 初始化
n3, m3 := 12, 13;         // 推断类型
p, q, r := 13;            // 一个值复制给所有变量：13, 13, 13
x, y := 1, "hello";       // 不同类型也可以
n, m = m, n;              // 交换，不引入临时变量
```

高级形式（book 5.5）：

```jai
b := 5;
a, b=, c := 1, 2, 3;      // b 是「修改」，a/c 是「声明」
a, d:, c = 4, 5, 6;       // d 是「声明」，a/c 是「修改」
```

- `b=` 表示该位置不是新声明，而是给已存在的 `b` 赋值；`d:` 表示在此处声明 `d`。
- 不允许链式赋值 `a = b = c;`，报 `Error: Operator '=' can only be used at statement level.`
- 多重赋值两侧类型必须匹配，否则报 `Type mismatch`。

### 2.5 常量

- 常量必须在编译期可求值；普通过程调用不能初始化 `::`：

```jai
PIA :: #run compute_pi();     // 正确：编译期执行
// PIA2 :: compute_pi();      // 错误：Declaration claims to be constant...
```

- `#run` 可以把运行期过程的结果「烘焙」成常量。
- 常量可以是静态值、枚举、结构体、过程；`main` 也是常量。
- 用 `is_constant(x)` 判断表达式是否为编译期常量。
- 修改常量报 `Error: Attempt to assign to a constant.`

### 2.6 作用域与遮蔽

- **数据作用域（全局）**：文件顶层，程序运行期间一直存在；导入/加载的代码也能看到（默认导出）。
- **命令式作用域**：过程体内、`if`/`while`/`for`/匿名块内；按顺序执行。
- 内层块可以声明同名变量遮蔽外层（`:=` 新建变量）；book 建议少用。
- 局部过程不能访问外层过程的局部变量（无闭包），但可以看到外层常量。
- 变量在离开作用域时自动释放（栈内存）。

```jai
outer := 42;
{
    outer := 99;    // 新变量，遮蔽外层
    print("%\n", outer);  // 99
}
print("%\n", outer);      // 42
```

### 2.7 常见声明错误

| 写法 | 错误 |
|---|---|
| `counter5 = 101;`（未声明） | `Error: Undeclared identifier 'counter5'.` |
| 同名重复声明 | `Error: Redeclaration of variable 'counter'.` |
| 给 `int` 赋 `"France"` | `Error: Type mismatch. Type wanted: int; type given: string.` |
| `::` 用非常量表达式初始化 | `Error: Declaration claims to be constant, but uses an expression that is not constant.` |

---

## 3. 类型系统总览

### 3.1 类型是一等公民

- 所有类型本身都是 `Type` 类型的值；`type_of(Type)` 还是 `Type`。
- 类型可以存进变量、作为参数传递、作为编译期参数、参与比较：

```jai
a: Type = float64;
b := int;                  // b 的值是 s64
c := type_of(42);          // s64
d := type_of(b);           // Type
assert(type_of(b) == Type);
assert(b == int);
```

- `size_of(Type)` 是 8 字节（64 位）。
- `Code` 也是类型，用于表示一段源码（见 15 章）。

### 3.2 基本类型

| 类别 | 类型 | 说明 |
|---|---|---|
| 布尔 | `bool` | 1 字节，`true`/`false` |
| 有符号整数 | `s8` `s16` `s32` `s64` `s128` | 二补码 |
| 无符号整数 | `u8` `u16` `u32` `u64` `u128` | |
| 别名 | `int` = `s64`，`uint`/`u64` 视上下文 | |
| 浮点 | `float32` `float64` | `float` = `float32` |
| 字符串 | `string` | 16 字节视图（`count: s64`, `data: *u8`），UTF-8，非零结尾 |
| 空类型 | `void` | 大小 0，无值 |
| 任意值 | `Any` | 16 字节，`{ type: *Type_Info, value_pointer: *void }` |
| 类型 | `Type` | 8 字节 |
| 代码 | `Code` | 编译期源码片段 |
| 指针 | `*T`、`**T`、`*void` | 8 字节 |
| 数组 | `[N]T`、`[]T`、`[..]T` | 静态数组 / 视图 / 动态数组 |
| 复合 | `struct`、`union`、`enum`、`enum_flags` | |
| 过程 | `(A, B) -> R` 或 `#type (...) -> ...` | 过程签名就是类型 |

### 3.3 `void`

- 大小 0，不能被其他类型 cast 成 `void`。
- 可以声明 `v: void;`，打印结果是 `void`。
- 过程 `f :: () -> void { v: void; return v; }` 是显式返回一个零字节值；`f :: () {}` 是完全不返回，两者不同。
- `void` 可以作为多态类型参数：`f(void)`。
- `void` 可以作为结构体成员，用来挂注释或配合 `#overlay` / `#place`：

```jai
Object :: struct {
    member: void;  @note
    #overlay member;
    x: float;
    #overlay member;
    y: float;
}
```

### 3.4 `Any`

```jai
x: Any = 3.0;
print("%\n", << cast(*float) x.value_pointer);   // 3

n: s32 = 5;
a: Any = n;
print("%\n", << a.type);        // {INTEGER, 4}
print("%\n", a.type.type);      // INTEGER
print("%\n", << cast(*s32) a.value_pointer);     // 5
```

- `Any` 是「带类型信息的 `void*`」。
- 取出值：先 `cast(*T)`，再解引用。
- `a.type` 在 Jai 中是 `*Type_Info`；Dai 已对齐（`type_of(a.type)` 输出 `*Type_Info`，`a.type.type` 可直接取到枚举 tag）。
- 任何类型都能赋给 `Any`；数组元素为 `Any` 时可以放不同类型。
- `print` 的变参就是 `..Any`，所以它能打印任意类型。

### 3.5 `Type_Info` 与反射

```jai
Type_Info :: struct {
    type:         Type_Info_Tag;
    runtime_size: s64;
}
```

`Type_Info_Tag` 的成员（book 16.2）：

```
INTEGER, FLOAT, BOOL, STRING, POINTER, PROCEDURE, VOID, STRUCT,
ARRAY, OVERLOAD_SET, ANY, ENUM, POLYMORPHIC_VARIABLE, TYPE, CODE,
VARIANT
```

- 每种具体类型有对应的 `Type_Info_XXX`，通过 `using #as info: Type_Info;` 继承公共字段。
- `type_info(T)` 返回具体指针（如 `*Type_Info_Struct`），可直接访问 `members`、`name`、`notes`、`flags` 等。
- 反射既可在编译期用，也可在运行期用（编译器默认把被引用的类型信息写进可执行文件）。
- 可用 `#type_info_none`、`#type_info_procedures_are_void_pointers` 或 `compiler_set_type_info_flags` 裁剪运行期类型信息。

### 3.6 类型别名与变体

```jai
Thread_Index :: s64;              // 完全等价的别名
TI :: s32;                        // 常量，值是 s32
```

变体（`#type`，见 15.7）：

```jai
Handle    :: #type,distinct u32;  // 与 u32 不同，需要显式 cast
Filename  :: #type,isa string;    // 可隐式转成 string
```

- `distinct`：新类型，不能与底层类型隐式互转，但可做数值运算。
- `isa`：可以隐式转成底层类型；不同 `isa` 变体之间仍不能互转。
- 反射：`cast(*Type_Info) Handle` 的 `.type` 是 `VARIANT`，`variant_of` 给出底层类型。

### 3.7 类型比较

```jai
assert(type_of(n) == int);
assert(type_of(x) != string);
assert(type_of(ps) == PolyStruct(int));   // 多态实例必须带参数
```

- `[4]int` 与 `[5]int` 是不同类型，但 `type_of` 都是 `Type`。
- 结构体多态实例必须写出完整参数，不能只写 `PolyStruct`。

---

## 4. 字面量

### 4.1 整数

```jai
42
0b1010_0010_0101_1111     // 二进制，41567
0x10                      // 十六进制，16
16_777_216                // 下划线分隔
```

- 整数默认推断为 `int`（`s64`）。
- 赋值给更窄类型时，编译器检查是否需要显式 cast；溢出报 `Loss of information`。

### 4.2 浮点

```jai
3.141592
5.98e24        // 科学计数法；必须写成 5.98e24，不能写 5e24
1.0e-6
0h3F800000     // IEEE-754 十六进制浮点
```

- 浮点字面量默认推断为 `float`（`float32`）。
- `1 == 1.0` 合法（数值类型之间比较允许混合）。
- `%` 取模不适用于浮点。

### 4.3 字符

Jai **没有 char 类型**。`#char "x"` 返回该单字符字符串首字节的数值，类型 `s64`：

```jai
f := #char "1";     // 49
if chg_str[i] == #char "."  chg_str[i] = #char "?";
```

- 字符串本身是 `[]u8` 的视图，索引得到的是 `u8`。
- 单引号 `'!'` 不是合法字符字面量。

### 4.4 字符串与转义

```jai
"Hello, 世界!"
```

转义序列（book 19.3）：

| 转义 | 含义 |
|---|---|
| `\e` | Escape |
| `\n` | 换行 |
| `\r` | 回车 |
| `\t` | Tab |
| `\"` | 双引号 |
| `\\` | 反斜杠 |
| `\0` | 值为 0 的字节 |
| `\xAB` | 十六进制字节 |
| `\d123` | 十进制字节（0–255） |
| `\uABCD` | 16 位 Unicode，UTF-8 编码 |
| `\UABCDEF12` | 32 位 Unicode，UTF-8 编码 |

### 4.5 多行字符串 `#string`

```jai
text := #string END
This
    is
  a
        multi-line
string.
END;
```

- `#string` 后面的 `END` 是自定义终止标记；内容从下一行开始，终止标记单独一行。
- 所有空白（缩进、换行、Tab）原样保留。
- 结束标记后可以跟逗号（用于数组/参数列表），也可以直接跟 `;`。
- 生成的是 `string` 常量，可直接作为 `#insert` 的代码文本。

### 4.6 数组字面量

```jai
numbers := int.[1, 3, 5, 7, 9];        // [5] s64
empty   := string.[];                  // count 0, data null
words   := string.["The", "number", "is", "odd."];
flags   :: Good_Fruit.[.APPLE, .GRAPE, .KIWI];
```

- 完整语法：`类型.[元素, ...]`。
- 无类型 `.[...]` 只在目标类型已知时可用（如传参、返回值、`arr: [N]int = .[...]`）。
- 空字面量 `.[]` 可用于返回空数组。
- 数组字面量是**静态数组**，通常放在只读段；把它赋给切片后写入会崩溃：

```jai
// numbers2: []int = .[1, 3, 5];  // 数据在只读段
// numbers2[0] = 42;              // 运行期 access violation
```

### 4.7 结构体字面量

```jai
vec2 := Vector2.{2.0, 6.28};
bob  := Person.{"Robert", 42, Vector2.{64.139999, -21.92}};
vec4 := Vector2.{y = 6.28, x = 2.0};    // 具名字段，可乱序
john := Person.{};                       // 全部默认值
```

- `类型.{...}` 前缀必须写，否则无法推断。
- 所有元素必须是编译期常量；不能直接放运行期变量（报 `All values provided in a struct literal must be constant...`）。
- 具名字段允许跳过有默认值的字段。
- 无类型 `.{...}` 只在目标类型已知时可用。
- 复合字面量 `{:Type: ...}` 是更老的 Jai 写法，book 使用 `.[...]` / `.{}`；Dai 只支持后者（见 24 章）。

### 4.8 枚举止与 `null`、`---`

```jai
dir: Compass_Direction = .EAST;    // 目标类型已知，可省略枚举名
logv := Log_Mode.VERBOSE;          // 目标类型未知时必须写全
p: *int;                           // 默认 null
q: *int = null;                    // 显式 null
x: float = ---;                    // 未初始化
```

- `null` 的类型是 `*void`，只能赋给指针。
- `.Member` 单独出现且没有目标类型时，报「绑定到未解析的一元 `.` 解引用」。

---

## 5. 运算符与表达式

### 5.1 算术与赋值

```jai
a + b, a - b, a * b, a / b, a % b
a += b, a -= b, a *= b, a /= b, a %= b
```

- 整数除法截断：`8 / 3 == 2`。
- `%` 只用于整数。
- **没有 `++` / `--`**。
- 除以零：编译期能看出来就报 `Error: Division by zero.`；运行期变量触发崩溃与栈回溯。

### 5.2 比较

```jai
==  !=  <  <=  >  >=
```

- 结果是 `bool`。
- 不同类型不能比较（`0 == false` 报错）；数值类型之间例外（`1 == 1.0` 为 `true`）。
- 字符串可以用 `==` / `!=` 比较内容（库实现），也可用 `compare` 得到字典序。

### 5.3 逻辑

```jai
!a        // 非
a && b    // 短路与
a || b    // 短路或
```

- `&&` 左侧为假时不再求值右侧；`||` 左侧为真时不再求值右侧。

### 5.4 位运算

```jai
a | b     // OR
a & b     // AND
a ^ b     // XOR
a << n    // 左移
a >> n    // 右移（算术移位，遵循 C 规则）
a <<< n   // 循环左移
a >>> n   // 循环右移
~a        // 按位取反
```

- 判断偶数：`n % 2 == 0` 或 `n & 1 == 0`。
- 判断 2 的幂：`n & (n - 1) == 0`。
- `enum_flags` 的掩码：`d &= ~SOUTH;`。

### 5.5 真假值（truthiness）

`if` / `while` / `ifx` 的条件可以是任意类型：

| 值 | 真值 |
|---|---|
| `0` | false |
| 非 0 数字 | true |
| `false` / `true` | false / true |
| `""` | false |
| 非空字符串 | true |
| `null` | false |
| 非空指针 | true |
| 空数组/空切片（`count == 0`） | false |
| 非空数组/切片 | true |
| 结构体 | **不能**直接作为布尔值（编译错误） |

- `cast(bool)` 对整数：只有 0 为 false，其他（包括负数）为 true。
- `xx true` / `xx false` 得到 1 / 0。

### 5.6 类型转换

三种写法：

```jai
b = cast(u8) c;            // 显式转换，带运行期范围检查
b = cast, no_check(u8) a;  // 不检查（更快，危险）
b = cast, trunc(u8) a;     // 截断高位
b = xx c;                  // 自动转换到目标类型，仍保留运行期检查
```

规则：

- 窄化、符号变化需要显式 cast； widening（`s8`→`s64` 等）可隐式。
- `cast` 溢出会运行期 panic：`Cast bounds check failed. Number must be in [0, 255]; ...`
- 浮点转整数会截断小数。
- `xx` 是语法糖，让编译器根据目标类型决定 cast；不能用于 int→bool（用 `cast(bool)`）。

### 5.7 三元表达式 `ifx`

```jai
c := ifx a > b then 10 else 1000;
name := ifx thing then thing.name else get_default_name();
y2 := ifx x else 1;          // 省略 then 分支：条件为真时取条件本身
y3 := ifx x > 5 else 0;      // 条件为真时取条件的值（bool 转数值？不推荐）
```

- 两个分支类型必须一致，且类型在编译期已知。
- 分支可以是代码块，最后一条语句的值作为结果。
- 省略 `then` 的形式相当于「条件为真时取值 1/条件本身」，book 示例仅用于数值/布尔场景，实际使用建议写全。
- 编译期版本是 `#ifx`（见 15.3），两者不要混淆。

### 5.8 范围 `..`

```jai
1..5        // 1, 2, 3, 4, 5（闭区间）
0..count-1
```

- `..` 只用于 `for` 循环与切片语义，不是运行期可传递的值。
- `for <` 反向迭代；`for <= flag` 用布尔决定是否反向。

### 5.9 解引用与取地址

```jai
p := *x;        // 取地址，p 的类型是 *T
v := <<p;       // 解引用（传统写法）
v2 := p.*;      // 解引用（新写法，推荐；与 << 生成的 AST 相同）
<<p = 42;       // 通过指针赋值
p.* = 42;
```

- book 10.1 说明：从 1.0.65 起推荐后缀 `.*`，`<<` 仍支持但计划逐步淘汰。
- 取地址再解引用互相抵消：`b := <<*a;` 等于 `a`。
- `.*` 不会在 `if` 单行无括号时产生解析问题，这是它被引入的主要原因。

### 5.10 可变参数与展开

```jai
var_args :: (args: ..int) { ... }
var_args(1, 2, 3);
var_args(..arr);            // 把数组元素展开成实参
var_args(args = ..arr);
```

- `..T` 参数在过程内是一个 `[]T` 视图。
- 变参必须是参数表最后一项（命名变参之后的所有实参都归它）。

### 5.11 运算符优先级

与 C 基本一致（高→低）：

```
后缀：调用 ()、索引 []、成员 .、后缀 .*
一元：!  ~  -  +  *（取地址）  <<（解引用）  xx  cast
乘除模：*  /  %
加减：+  -
移位：<<  >>  <<<  >>>
关系：<  <=  >  >=
相等：==  !=
按位与：&
按位异或：^
按位或：|
逻辑与：&&
逻辑或：||
赋值/条件表达式：=  +=  ...  ifx
```

- 不确定时加括号；book 明确建议复杂表达式用括号提升可读性。

### 5.12 格式字符串中的 `%`

- `print` / `sprint` / `tprint` / `print_to_builder` 用 `%` 作为占位符。
- `%1`、`%2` 按参数位置取值；`%` 单独出现按顺序取值。
- 字面百分号写作 `\%`。
- `print("...")` 只有一个参数时，它必须是 `string`；打印数字要写 `print("%\n", 42)`。
- 参数数量不匹配会产生**警告**，并只使用前 N 个参数。

---

## 6. 语句与控制流

### 6.1 `if` / `else`

```jai
if dead {
    print("Game over!");
} else {
    print("Still alive.");
}

if a == b  print("equal\n");           // 单语句可省略 {}
if dead then exit;                      // then 可选，用于消除解析歧义

if health >= 50 {
    ...
} else if health >= 20 {
    ...
} else {
    ...
}
```

规则：

- 条件**不需要**括号；`if (x) { }` 也合法。
- 单语句时 `{ }` 可省略，但 `then` 在紧跟 `<<` 等记号时是必要的，book 建议单行加括号。
- `then` 只是可选的引导词，不改变语义。
- 条件使用 truthiness（见 5.5）：`if ptr` 等价于 `if ptr != null`，`if str` 等价于非空字符串。
- 经典 C 错误 `if a = 5` 被编译器拦截：`Error: Operator '=' can only be used at statement level.`
- `if` 是否支持「初始化语句」形式（`if x := f() { }`）在 book/Wiki 正文中没有明确示例，本文不把它当作已确认语法；Dai 目前不支持（见 24 章）。

### 6.2 `if`-`case`（Jai 的 switch）

```jai
if a3 == {
    case 0;
        print("case 0\n");
    case 1;
        print("case 1\n");
    case;                       // 默认分支
        print("default\n");
}
```

- 语法固定为 `if 表达式 == { case 值; ... }`。
- 每个 `case` 可以有多个语句，不需要 `{ }`。
- `case;`（无值）是默认分支。
- 默认**不穿透**；只有显式写 `#through;` 才会执行下一个 case（与 C 相反）：

```jai
if a4 == {
    case 0;
        print("case 0\n");
    #through;
    case 1;
        print("case 1\n");
}
```

- `#complete` 要求枚举所有成员，缺一个就报错：

```jai
if #complete a5 == {
    case Val.A; ...
    case Val.B; ...
    case Val.C; ...
}
```

- 可用于整数、字符串、枚举、`bool`、数组、浮点（浮点要警惕精度）。
- 也常用于类型分派：

```jai
if doc.type == {
    case Video_File;
        vid := cast(*Video_File) doc;
    case Audio_File;
        aud := cast(*Audio_File) doc;
    case;
        print("invalid type\n");
}
```

### 6.3 `while`

```jai
while n < 10 {
    n += 1;
}

while n < 10  n += 1;              // 单语句

while str {                         // 非空字符串继续
    print(str);
    str = "";
}

while counting := count2 > 0 {      // 命名条件
    if count2 == 5  break counting;
    count2 -= 1;
}
```

- 命名条件（`while 名字 := 表达式`）的作用是给循环一个标签，供 `break 名字;` / `continue 名字;` 跳出外层循环。
- 循环内 `defer` 在每次迭代结束时执行（不是函数结束时）——这是 Jai 与 Go 的差异。
- 常用惯用法：把计数器递增写成 `defer x += 1;`，保证 `break`/`continue` 时也会递增。

### 6.4 `for`

#### 6.4.1 范围

```jai
for 1..5          print("%\n", it);      // 1..5，含 5
for number: 1..5  print("%\n", number);  // 自定义变量名
for < i: 0..5     print("%\n", i);       // 反向：5 4 3 2 1 0（Wiki）
for 0..arr.count-1 { ... }
```

- `start..end` 是**闭区间**；要半开区间就写 `end-1`。
- `start` / `end` 可以是变量、表达式、过程调用。
- 不写变量名时用隐式 `it`；一旦自己命名，`it` 不再存在。
- 反向迭代写 `for < 变量: 起始..结束`，`<` 会把同一区间反向遍历（Wiki：`for < i: 0..5` 得到 5→0）。book 15A 写作 `for < i: 5..0`（max..min），与 Wiki 冲突，**按 Wiki 采用 `0..5`**。
- book 另给出 `for <= 布尔变量 容器`：布尔为真时反向，为假时正向。
- 范围循环里只有 `it`，**没有 `it_index`**。

#### 6.4.2 遍历数组/切片/动态数组

```jai
for arr            print("%\n", it);            // 值
for arr            print("%\n", arr[it_index]); // it == arr[it_index]
for f: arr         print("%\n", f);             // 自定义值变量
for v, ix: arr     print("%\n", ix, v);         // 值 + 索引（顺序固定）
for *elem: arr {                                 // 指针迭代，可修改元素
    <<elem = <<elem * 2;
    // 更短：elem.* = elem.* * 2;
}
for < arr          print("%\n", it);            // 反向
```

- 静态数组、切片、动态数组都支持。
- `it` 是只读的值副本；要修改原数组必须用 `for *elem:`。
- `it_index` 从 0 开始。
- 对动态数组，循环中可以用 `remove it;` 删除当前元素（O(1) 无序删除：与最后一个元素交换后弹出）。
- `remove` 只对动态数组有效，静态数组不行。

#### 6.4.3 遍历字符串

```jai
for i: 0..str.count-1  print("%\n", str[i]);   // 按字节
for cast([]u8) str     print("%\n", it);       // 转成字节切片后迭代
```

- `for str` 不合法（字符串不是数组容器）。
- 迭代单位是**字节**，不是 Unicode 码点；`"世界"` 的 `count` 是 6。

#### 6.4.4 自定义 `for`：`for_expansion`

当容器不是内建数组时，可以定义同名约定的宏：

```jai
for_expansion :: (list: *LinkedList, body: Code, flags: For_Flags) #expand {
    iter := list;
    i := 0;
    while iter != null {
        iter = iter.next;
        if !iter break;
        `it := iter.data;
        `it_index := i;
        #insert body;
        i += 1;
    }
}
```

调用：

```jai
for lst {
    print("item % is %\n", it_index, it);
}

for :looping lst { ... }              // 指定另一个展开宏名
for :looping value, index: lst { ... } // 重命名循环变量
```

规则：

- 签名固定为 `(容器, body: Code, flags: For_Flags)`。
- `For_Flags` 在 Preload 中：`POINTER`（按指针遍历）、`REVERSE`（`for <`）。
- 循环变量约定使用反引号首次声明：`` `it ``、`` `it_index ``，表示注入调用者作用域。
- 没有定义 `for_expansion` 却写 `for 自定义容器`，报 `Error: Undeclared identifier 'for_expansion'`。
- 多个展开宏可用 `for :名字` 选择。
- 内建数组循环优先于用户宏；要强制走自定义宏，显式写 `:for_expansion`。

#### 6.4.5 其他限制

- 没有 `for ... else`。
- 没有 `goto`。
- `for` 的迭代变量作用域只在循环体内。

### 6.5 `break` / `continue` / `remove`

```jai
for i: 0..5 {
    if i == 3  break;          // 跳出最内层
    if i == 2  continue;       // 跳过本次
}

for i: 0..5 {
    for j: 0..5 {
        if i == 3  break i;    // 跳出名为 i 的外层循环
        if j == 2  continue i; // 跳到外层 i 的下一次
    }
}

for arr {
    if it == 5  remove it;     // 仅动态数组
}
```

- `break 变量名` / `continue 变量名` 使用循环的迭代变量或 `while` 的条件名作为标签。
- `remove it;` 必须位于遍历动态数组的 `for` 中。

### 6.6 `defer`

```jai
file, success := file_open("a.txt");
if !success { return; }
defer file_close(*file);

mutex: Mutex;
lock(*mutex);
defer unlock(*mutex);

n := 3;
defer print("end\n");          // 作用域结束时执行
```

- `defer` 后的语句/块在当前**作用域**结束时执行。
- 多个 `defer` 按 **LIFO** 逆序执行。
- 循环中的 `defer` 在**每次迭代**结束时执行，而不是函数结束。
- 变量在真正执行 `defer` 时读取的是**当时的值**：

```jai
x := 123;
defer print("x is %\n", x);   // 最后打印 234
x = 234;
```

- 匿名块中的 `defer` 只在该块结束时执行。
- 常用：打开文件/加锁/分配内存后立刻写 `defer`，避免忘记释放。

### 6.7 匿名代码块

```jai
{
    n := 10;
    print("%\n", n);
}
// n 在此不可见
```

- 匿名块建立新作用域，但不能作为表达式返回值（不像 Rust）：

```jai
// x := { 42 };   // Error: Unable to parse an expression to the right of this binary operator.
```

---

## 7. 过程

### 7.1 声明与调用

```jai
square :: (x: float) -> float { return x * x; }
sum    :: (x: int, y: int, z: int) -> int { return x + y + z; }
no_ret :: () { print("hi\n"); }
lamb   :: (a, b) => a + b;          // 单表达式 lambda
```

- `名字 :: (参数: 类型, ...) -> 返回类型 { 体 }`。
- 参数必须逐个写类型（不能 `a, b: int` 这样合并到参数表里）。
- 无返回值时可省略 `->`，或写 `-> void`。
- 调用：`sum(1, 2, 3)`；参数类型不匹配报 `Number mismatch. Type wanted: int; type given: float32.`
- 过程可以定义在 `main` 之前或之后，顺序无关；但**局部过程**必须先定义后使用。

### 7.2 返回值

```jai
proc1 :: () -> int, int { return 3, 5; }
proc2 :: () -> a: int, b: int { return 100, 200; }           // 命名返回
proc3 :: (v: bool) -> a: int = 100, b: int = 200 {          // 带默认值
    if v then return;          // 返回 100, 200
    else     return 1_000_000; // a=1000000, b=200
}
```

- 多返回值用 `,` 分隔，必要时可加括号 `(int, int)`（当过程作为实参时必须加括号）。
- `a, b := proc1();` 接收全部；`a := proc1();` 只接收第一个；用 `_` 丢弃：

```jai
result, ok, _ := to_integer(text);
```

- 返回值通过寄存器返回，不是元组对象。
- 命名返回值的名字**不是变量声明**，只是给程序员看的注释（Wiki 明确说明）；仍需在过程体内 `return`；只写 `return;` 时返回声明中给出的默认值。
- `#must` 强制调用点接收返回值：

```jai
mult :: (a: float, b: float) -> float #must { return a * b; }
// mult(1, 2);   // Error: Return value 1 is being ignored, which is disallowed by #must.
m := mult(1, 2);
```

### 7.3 具名实参与默认参数

```jai
square :: (x: float) -> float { return x * x; }
square(x = 3.0);

hello :: (a := 9, b := 9) { ... }
hello();          // 9, 9
hello(1);         // 1, 9
hello(b = 42);    // 9, 42
```

- 任何参数都可以用 `名字 = 值` 传入，顺序任意。
- 默认值可以用 `:=` 自动推断类型；默认值不必是字面量，可以是变量或过程调用。
- 一旦开始用具名实参，后续实参也必须具名（不能切回位置实参）。
- 部分命名允许，但编译器会严格检查。
- 调用时可以跳过带默认值的参数（Dai 已支持）。

### 7.4 局部过程与闭包限制

```jai
main :: () {
    add :: (x: int, y: int) -> int { return x + y; }
    print("%\n", add(1, 2));
}
```

- 局部过程只在定义它的过程内可见。
- **不支持闭包**：局部过程不能访问外层过程的局部变量，报：

```
Error: Attempt to use a variable from an outer stack frame. (Closures are not supported.)
```

- 局部过程可以使用外层作用域的**常量**。

### 7.5 按值传递与指针

```jai
passing_copy :: (m: int) { m = 108; }
passing_pointer :: (m: *int) { <<m = 108; }
```

- 默认按值传递；修改参数不影响调用者。
- 小于等于 8 字节的基本类型按值传递；更大的值可能按引用传递，但语义上仍是不可修改的副本。
- **结构体参数不可变**：

```jai
perlin :: (p: Vector2) -> Vector2 {
    // p *= 2;             // Error: Can't assign to an immutable argument.
    p_ := p;
    p_ *= 2;
    return p_;
}
```

- 要修改调用者的数据，显式传指针。
- `.` 会自动解引用指针，不需要 `->`：

```jai
change_name :: (pers: *Person) { pers.name = "Jon"; }
```

### 7.6 内联

```jai
test_inline :: inline (x: int) { ... }   // 定义处默认内联
test_no_inline :: no_inline (x: int) { ... }

inline test_local(1);       // 调用点强制内联
no_inline test_local(1);    // 调用点强制不内联
```

- `inline` 是强制请求，不是提示；递归过程等情况下可能无法内联。
- 也可在过程定义前写 `:: inline`。

### 7.7 重载

```jai
proc1 :: (n: u8)  -> u8  { return n * 2; }
proc1 :: (n: u16) -> u16 { return n * 2; }
```

- 同名过程只要参数表不同即可重载。
- 重载解析选择「最接近、最窄」的匹配；局部重载优先于全局。
- 同一作用域中参数表完全相同会报：

```
Error: Two overloaded definitions of the same procedure can't have identical argument lists.
```

- 跨模块同名过程若签名完全相同则冲突（Dai 按此规则实现）；不同签名可合并。
- 多态过程与重载的歧义用 `#modify` 解决（见 12.6）。

### 7.8 递归与 `#this`

```jai
factorial :: (n: int) -> int {
    if n <= 1 return 1;
    return n * #this(n - 1);
}
```

- `#this` 是当前过程/结构体/数据作用域的编译期常量。
- `is_constant(#this)` 为 `true`。
- 在结构体里可以写 `pointer: *#this;` 表示自指针。
- 递归过深会栈溢出：`The program crashed because of a stack overflow.`

### 7.9 匿名过程与 lambda

```jai
() { print("called\n"); }();               // 立即调用

anproc := () { print("named-ish\n"); };
anproc();

a := () -> int { return 1; }();
b := (s: int) -> int { return s * 2; }(3);

lam := (x) => x + 100;                     // lambda，参数类型推断
```

- lambda 的参数/返回类型可省略，由上下文推断。
- 匿名过程也可以有返回值和参数。
- lambda 是匿名过程的简写，不是闭包；同样不能捕获外层变量。

### 7.10 过程值与过程类型

```jai
p_ptr: (int, int, int) -> int = sum;
d := p_ptr(1, 2, 3);

print("%\n", type_of(sum));   // procedure (s64, s64, s64) -> s64
print("%\n", sum);            // procedure 0x...
print("%\n", cast(*void) sum);// 0x...
```

- 过程签名就是类型；过程可以赋值、传参、返回、比较（与 null 或其他过程值）。
- `#type (...)` 用于把过程签名显式写成类型，尤其用于 C 回调：

```jai
Callback :: #type (level: u16, text: *u8, ctx: *void) -> void #c_call;
```

### 7.11 参数烘焙 `#bake_arguments`

```jai
add :: (a, b) => a + b;
add10 :: #bake_arguments add(a = 10);     // 得到只接受 b 的新过程

mult :: (a: float, b: float) -> float { return a * b; }
mult1 :: #bake_arguments mult(b = -9);
```

- 在编译期固定部分实参，生成**一个新的过程**（不是闭包）。
- 与默认参数不同：默认参数仍只有一个过程；`#bake_arguments` 生成独立实例。

### 7.12 自动烘焙 `$` 与 `$$`

```jai
proc :: ($a: int) -> int { return a + 100; }        // a 必须是编译期常量
proc2 :: ($$a: int) -> int {                        // 可选烘焙
    #if is_constant(a) { return a + 100; }
    else               { return a * 2; }
}
```

- `$a`：实参必须是可烘焙的字面量/常量；传变量报：

```
Error: The declaration of argument 1 requires a value bake (it is declared with a $ before the identifier),
but this expression is not a bake-able literal (its type is s64).
```

- `$$a`：常量时烘焙，非常量时按普通参数处理，用 `#if is_constant(a)` 分支。
- 这是编译期柯里化；Jai 没有运行期柯里化。
- Dai 中若过程没有显式返回类型，`#if is_constant($$参数)` 可能报 `the '#if' condition must be a constant`；写成 `-> int` 等带返回类型的形式即可（见 24.2）。

### 7.13 过程相关指令

| 指令 | 作用 |
|---|---|
| `#this` | 当前过程/类型/作用域常量 |
| `#procedure_name()` | 编译期过程名 |
| `#deprecated "msg"` | 调用时产生弃用警告 |
| `#dump` | 打印该过程的字节码 |
| `#must` | 返回值必须被接收 |
| `#intrinsic` | 映射到编译器内建指令（Preload 中的 memcpy 等） |
| `#c_call` | 使用 C 调用约定 |
| `#foreign` | 声明外部符号（见 18 章） |
| `#program_export` | 导出符号（见 19 章） |
| `#no_context` | 过程不使用 Context |
| `#elsewhere` | 声明实现在别处 |
| `#bake_arguments` | 编译期固定部分实参 |
| `#bake_constants` | 编译期固定多态类型参数（见 12.7） |

---

## 8. 结构体、联合与枚举

### 8.1 结构体声明

```jai
Person :: struct {
    name:     string;
    age:      int;
    location: Vector2;
}

Vector3 :: struct {
    x, y, z: float;          // 同类型字段可合并
}
```

- 字段形式 `名字: 类型;`，全部公开；`_` 前缀只是约定。
- 字段可以有默认值：

```jai
Vector2d :: struct {
    x: float = 1;
    y: float = 4;
}

Vector2un :: struct {
    x: float = ---;      // 不初始化
    y: float = ---;
}
```

- 结构体可以嵌套、匿名：

```jai
state: struct { a, b: int; };       // 匿名结构体变量

Vector3 :: struct {
    union {
        struct { x, y, z: float; }
        struct { r, g, b: float; }
        struct { s, t: float; }
    }
}
```

- 结构体定义必须出现在数据作用域（文件顶层）或合法的局部作用域。
- 结构体不能 cast 成 `bool`。
- 声明结构体不分配内存；创建实例才分配。

### 8.2 实例与字段访问

```jai
v: Vector2;             // 栈上，零值
v.x = 42;               // 点号自动解引用
bob := New(Person);      // 堆上，返回 *Person
bob.name = "Robert";     // 不需要 -> 或 (*bob)
print("%\n", bob);       // 打印地址
print("%\n", <<bob);     // 打印内容
```

- 字段在内存中按声明顺序连续排列。
- 指针访问字段同样用 `.`。

### 8.3 结构体字面量

```jai
vec2 := Vector2.{2.0, 6.28};
bob2 := Person.{"Robert", 42, Vector2.{64.139999, -21.92}};
vec4 := Vector2.{y = 6.28, x = 2.0};
empty := Person.{};
```

- 必须写 `类型.` 前缀。
- 所有值必须是编译期常量。
- 具名字段可乱序、可跳过有默认值的字段。
- `Type.{}` 得到全默认值。

### 8.4 堆上的结构体

```jai
bob := New(Person);
defer free(bob);
bob.name = "Robert";
print("%\n", <<bob);

ps := New(Person);
defer free(ps);
<<ps = .{"Jim", 67};       // 通过指针赋结构体字面量
```

- `New(T)` 返回 `*T`，内存默认清零并应用字段默认值。
- 大对象/大量对象用堆；小对象优先栈。
- `Dynamic_New(T)` 用于类型在编译期未知的场景（Basic 模块）。

### 8.5 递归结构体

```jai
LinkedList :: struct {
    data: s64;
    next: *LinkedList;     // 必须是指针
}
```

- 自引用字段必须用指针，否则报循环依赖：

```
Error: The program contains circular dependencies.
Cycle:
  [0] declaration of 'owned_a' ...
      depends on [1]
  [1] Node ...
      depends on [0]
```

### 8.6 `using` 与字段提升

```jai
Person :: struct { name: string; }
Patient :: struct {
    using pe: Person;
    disease: string;
}

pat1.name = "Johnson";     // 等价于 pat1.pe.name
using pat1;
print("%\n", name);        // 把实例当命名空间
```

- `using` 把被包含结构体的字段提升到外层（组合模拟继承）。
- `using` 也可用于局部变量、过程参数。
- 命名冲突时用修饰符：

```jai
using,except(length) position: Vector3_With_Length;
using,only(w, y) orientation: Quaternion;
using,map(some_proc) x: Some_Struct;
```

- `except` 排除指定名字；`only` 只导入列表中的名字；`map` 把冲突名字映射为其他名字。
- 过程参数上直接写 `using`：

```jai
print_position_c :: (using entity: *Entity) {
    print("%\n", position.x);
}
```

### 8.7 `#as` 与隐式上转

```jai
Employee :: struct {
    using #as p: Person;
    profession: string;
}

p1: Person;
p1 = emp1;          // 合法：Employee 隐式转 Person
// p1 = pat1;       // 不合法：Patient 没有 #as，不能隐式转
```

- `using #as 名字: 基础结构体;` 同时做字段提升 + 隐式上转。
- 也可写成 `#as using 名字: 基础结构体;`（book 12.8）。
- 上转只保留基础结构体部分的字段。
- `#as` 也可以直接标在字段上，使结构体可隐式转成该字段的类型：

```jai
Number :: struct {
    #as i: int;
    f: float = 3.14;
}
function(Number.{42, 3.1415});   // 当作 int 42 传入
```

- 可以有多个 `#as` 字段。
- 指针上转/下转需要 `cast`，没有运行时类型检查：

```jai
doc := cast(*Video_File) base_ptr;
```

- 常见实体系统模式：基础结构体存 `type: Type`，运行时按 `type` 分支再 `cast`。

### 8.8 结构体里的过程

```jai
Obj :: struct {
    x: int;
    set_x :: (obj: *Obj, x: int) { obj.x = x; }
}

Obj.set_x(*o, 100);
```

- 结构体内的过程只是把结构体当作**命名空间**，不是方法。
- 不能写 `o.set_x(100)`（参数数量不匹配）；Jai 不会自动传 `self`。
- 可以用 `using` 或自由过程模拟方法。

### 8.9 结构体参数（编译期）

```jai
A_Struct :: struct (param := "Hello") {
    x := OUTER_VALUE;
    y := param;
}

a: A_Struct;                      // {5, "Hello"}
b: A_Struct(param = "Sailor!");   // {5, "Sailor!"}
```

- 结构体可以有编译期参数，带默认值；实例化时可覆盖。
- 参数通过 `a.param` 访问，但不是运行期字段。
- 可以引用外部常量。
- 可以传类型：

```jai
Entity :: struct (Payload: Type) {
    payload: Payload;
}
thing: Entity(struct { name := "Volodimir"; typos := false; });
```

- 带 `$` 的写法也常见：`Vec :: struct($T: Type, $N: s64) { values: [N]T; }`；book 未解释带不带 `$` 的差异，两种都被接受。

### 8.10 对齐

```jai
Accumulator :: struct {
    accumulation: [2][256] s16 #align 64;
    computedAccumulation: s32;
} #no_padding

global_var: [100] int #align 64;
big: [16] u8 #align 64;
```

- `#align N` 让字段相对结构体起始地址按 N 对齐；结构体起始地址也必须对齐。
- 常用于 SIMD、缓存行对齐。
- `#no_padding` 表示不额外填充（book 说通常需要每个成员也 `#align 1` 才可靠）。
- `NewArray(n, T, alignment=64)` 可以把堆数组按 64 字节对齐。

### 8.11 联合 `union`

```jai
T :: union {
    a: u16 = 0;
    b: float64 = 5.0;
    c: Type;
}

// 等价写法：
Ts :: struct {
    a: u16;
    #place a;
    b: float64;
    #place a;
    c: Type;
}
```

- 同一时间只有一个字段有效；大小等于最大成员。
- 给一个字段赋值后再读另一个字段是未定义行为（通常读到「乱码」）。
- `#place 某字段;` 表示「替换该字段的位置」。
- 匿名的 `union { ... }` 可以嵌在结构体里，用于同一块内存的不同视图（如 `x/y/z` 与 `r/g/b`）。
- 成员可以是 `void`，用来占位/挂注释。

### 8.12 枚举 `enum`

```jai
Compass_Direction :: enum {
    NORTH;      // 0
    SOUTH;      // 1
    EAST;       // 2
    WEST;       // 3
}

Key_Code :: enum u32 { UNKNOWN; ARROW_LEFT; ... }   // 指定底层类型
Log_Mode2 :: enum { NONE; MINIMAL; EVERYDAY :: 300; VERBOSE; }  // 300, 301
```

- 成员默认从 0 开始自增；可以显式指定值，后续成员从该值继续自增。
- 默认底层类型是 `s64`；可指定 `u8/u16/u32/...`。
- 成员访问：`Compass_Direction.EAST`；类型已知时可写 `.EAST`。
- `using Compass_Direction;` 后可直接写 `NORTH`。
- 匿名的 `enum { ... }` 可作为变量类型。
- 枚举声明上可以加 notes：`An_Enum :: enum_flags @Hi @There { ... }`。

#### `#specified`

```jai
Operating_Systems :: enum u16 #specified {
    VMS      :: 1;
    ATT_UNIX :: 2;
    WINDOWS  :: 3;
    GNU_SLASH_LINUX :: 4;
}
```

- 要求每个成员显式写值，禁止自增。
- 声明「这些数值是稳定协议/序列化格式，不随成员增删而改变」。
- 反射：`info.enum_type_flags & .SPECIFIED`。

#### `enum_flags`

```jai
Direction :: enum_flags u8 {
    EAST;    // 1
    NORTH;   // 2
    WEST;    // 4
    SOUTH;   // 8
}

d = EAST | WEST | NORTH | SOUTH;
d &= ~SOUTH;
```

- 成员值是连续的 2 的幂。
- 支持 `|`、`&`、`~`、`^` 等位运算；结果仍是该枚举类型。
- 可用于权限/状态组合。

#### 枚举反射

```jai
low, high := enum_range(Direction);
values := enum_values_as_s64(Direction);
names := enum_names(Direction);

x: Direction;
y: Direction.loose;     // type_of(y) == s64
```

- `Direction.loose` 取得底层整数类型。
- 枚举不自动可迭代；要遍历用 `enum_values_as_s64` 或 `enum_names`。

### 8.13 Notes（注解）

```jai
Person :: struct @Version9 {
    name: string;
    age: int;
    location: Vector2;  @NoSerialize
}

generate_code :: () { ... } @RunWhenReady
```

- `@Name` 是字符串标签，挂在结构体/字段/过程/枚举上。
- 存放在 `Type_Info_...notes` 中，编译期和运行期都可读取。
- 不是结构化注解，只是字符串；常见约定：`@NoSerialize`、`@Test`、`@Incomplete`、`@Refactor`、`@Cleanup`、`@Temporary`。
- 也可用于代码注释中的检索标记。

### 8.14 结构体复制与 `memcpy`

```jai
S :: size_of(Rectangle);
temporary: [S] u8;
memcpy(temporary.data, *r, S);
memcpy(*t, temporary.data, S);
```

- 结构体赋值本身就是按值复制；`memcpy` 用于字节级复制/序列化。
- 含指针/字符串的结构体做 `memcpy` 只是浅拷贝。

---

## 9. 数组、字符串与视图

### 9.1 三种数组

| 类型 | 语法 | 大小信息 | 内存 |
|---|---|---|---|
| 静态数组 | `[N]T` | 编译期固定 | 栈/全局/结构体内 |
| 数组视图（切片） | `[]T` | `count` + `data` | 指向别处，不拥有 |
| 动态数组 | `[..]T` | `count` + `data` + `allocated` + `allocator` | 堆，可增长 |

Preload 中的定义（book 18.4.2 / 18.5）：

```jai
Resizable_Array :: struct {
    count:     s64;
    data:      *void;
    allocated: s64;
    allocator: Allocator;
}

Array_View_64 :: struct {
    count: s64;
    data:  *u8;
}
```

- 所有数组都有 `.count` 和 `.data`。
- 字符串就是 `[]u8` 视图，`Newstring` 与 `Array_View_64` 布局相同。

### 9.2 静态数组

```jai
a: [4] u32;                    // 零值 [0, 0, 0, 0]
N :: 100;
b: [N] int;                    // 长度可以是常量
arr := int.[1, 2, 3];          // 字面量
m: [4][4] float;               // 二维
```

- 索引 `0 .. count-1`。
- 编译期已知的越界立即报错：

```
Error: Subscript is out of array bounds. (The attempted index is 100, but the highest valid index is 99.)
```

- 运行期变量索引越界触发 panic 与栈回溯。
- `#no_abc` 可关闭过程内的数组边界检查（生产环境提速）。
- 数组可用作布尔：非空为 true。
- 多维数组字面量：

```jai
array3 := [2] int.[int.[1,0], int.[0,3]];
ramp := ([3] float).[.[0,0,0], .[0,0,1], .[1,1,1]];
```

### 9.3 动态数组

```jai
arr: [..] int;
defer array_free(arr);

array_add(*arr, 5);
array_add(*arr, 9, 13);          // 一次加多个
array_reserve(*arr, 50);         // 预留容量
array_find(arr, 5);              // -> bool
array_copy(*dst, src);
dst = array_copy(src);           // 返回新数组
array_reset(*arr);               // 清空，保留容量
```

- `array_add` 需要数组指针；有一个重载返回新元素的指针：

```jai
subscriptions: [..]Subscription;
sub := array_add(*subscriptions);
sub.name = "John";
```

- `peek` 读最后一个元素；`pop` 取出并移除最后一个。
- 循环中 `remove it;` 是无序删除（O(1)）；要保持顺序用 `array_ordered_remove_by_index(*arr, index)`。
- 动态数组扩容可能移动内存：扩容后旧的元素指针/视图全部失效。

### 9.4 数组视图（切片）

```jai
static_array := int.[0,1,2,3,4,5];
view: []int = static_array;      // 自动转视图
view[3] = 42;                    // 修改底层数组

v: []int = dyn_array;            // 视图指向动态数组
v.data += 2;                     // 手动调整起点
v.count = 3;                     // 手动调整长度
```

- 视图不拥有内存，不需要 `free`。
- 静态数组、动态数组都能自动转换成视图，所以过程参数写 `[]T` 最通用。
- 运行时做边界检查。
- 通过修改 `.data` / `.count` 可以切片，但没有内建 `arr[a..b]` 语法；book 用指针偏移实现。
- **危险**：对动态数组取视图后如果继续 `array_add` 导致扩容，视图会指向旧内存（悬空）。规则：确定不再扩容后再取视图。

### 9.5 传给过程

```jai
print_int_array :: (arr: [] int) {
    for arr print("% - ", it);
}
```

- 参数写 `[]T`，调用时可传静态数组、动态数组或视图。
- 数组按「指针 + 长度」传递，不会像 C 那样退化成裸指针，因此过程内能检查边界。

### 9.6 字符串

```jai
str := "Hello.";
print(str.count);              // 5
print(str.data);               // 指向首字节
print(str[5]);                 // 46（'.' 的 ASCII）
```

- `string` 是 `{ count: s64, data: *u8 }`，UTF-8 编码、非零结尾。
- `"世界"` 的 `count` 是 6（每字 3 字节）。
- 字符串字面量在只读段，**不可修改**；写 `str[i] = ...` 会崩溃。
- 字符串可以用作布尔：空串 false，非空 true。
- 字符串可以隐式转 `[]u8`，也可 `cast([]u8) str`。

#### 修改字符串内容

```jai
// 1) sprint 复制到堆
s := sprint("%", str);
defer free(s);
s[0] = #char "H";

// 2) 复制到栈缓冲区
SIZE :: "Hello.".count;
mem: [SIZE] u8;
memcpy(mem.data, str.data, str.count);
s2 := to_string(mem.data, mem.count);

// 3) copy_string 复制到堆
s3 := copy_string(str);
defer free(s3);
```

#### 字符串与 C 字符串

```jai
c := to_c_string(str);     // 堆分配，零结尾
defer free(c);
len := c_style_strlen(c);
s := to_string(c);          // C 字符串 -> Jai 字符串
```

- Jai 字符串不是零结尾；C 函数只看到首字节指针时长度会错（book 示例 `strlen(str)` 得到 1）。
- 字符串**常量**会被编译器做成零结尾，可以直接传给 C（但 `y := "Hello"` 这种变量不能隐式转 `*u8`）。
- `to_c_string` 需要手动 `free`。

#### 字符串操作（Basic / String 模块）

```jai
copy_string, string_to_int, string_to_float, parse_int, parse_float,
to_integer, equal, equal_nocase, compare, compare_nocase,
contains, begins_with, ends_with, join, split, split_from_left,
find_index_from_left, find_index_from_right,
trim, trim_left, trim_right, replace, replace_chars,
slice, to_lower_in_place, to_upper_in_place,
to_c_string, c_style_strlen, to_string
```

- `to_integer :: (s) -> result: int, success: bool, remainder: string`。
- `join` 支持 `separator`、`before_first`、`after_last`。
- `split` 返回 `[]string`；不做引号转义，CSV 含逗号字段会错位。

#### `String_Builder`

```jai
builder: String_Builder;
defer free_buffers(*builder);
init_string_builder(*builder);

append(*builder, "One!");
append(*builder, "Two!");
print_to_builder(*builder, " number %, text %.", n, text);

s := builder_to_string(*builder);
```

- 适合多次拼接；`append` 有字符串、字节、`*u8 + length` 等重载。
- `builder_string_length(*builder)` 查长度。
- `builder_to_string` 默认用 `context.allocator`，可指定 allocator。
- 用 `defer free_buffers(*builder)` 释放内部缓冲。

### 9.7 `memcpy` / `memset`

```jai
memcpy :: (dest: *void, source: *void, count: s64) #intrinsic;
memcmp :: (a: *void, b: *void, count: s64) -> s16 #intrinsic;
memset :: (dest: *void, value: u8, count: s64) #intrinsic;
```

- 来自 Preload，不需要 `#import "Basic"`。
- `memcpy(*dst, *src, size_of(T))` 是结构体浅拷贝的常用写法。

### 9.8 数组的常见坑

1. 静态数组字面量常在只读段，赋给视图后写入会崩溃。
2. 动态数组扩容后，之前取得的视图/元素指针失效。
3. `it` 是只读副本；修改元素必须 `for *elem:` 或用索引。
4. `it_index` 只在内建数组循环中存在，范围循环没有。
5. 数组不能直接 `==` 比较（字符串可以）；要逐元素比较或 `memcmp`。
6. 字符串索引是字节，不是 Unicode 码点。

---

## 10. 指针与内存管理

### 10.1 指针基础

```jai
a := 42;
p := *a;            // p: *s64，取地址
print("%\n", p);    // 地址
print("%\n", <<p);  // 42
<<p = 43;           // 通过指针写
print("%\n", p.*);  // 43（后缀解引用，等价于 <<p）

ptr1: *int;         // 默认 null
ptr2: *void = ptr1; // 任意指针可隐式转 *void
ptr3 := cast(*int) ptr2;  // 反向需要 cast
```

- 指针大小 8 字节。
- `*T` 指向 T；`**T` 指向 `*T`，可多层。
- `null` 是 `*void` 类型的值；解引用 null 会崩溃（`Null pointer access`）。
- 没有引用类型；函数要修改外部数据就传指针。
- `.` 会自动解引用，所以 `p.field` 不需要 `(*p).field` 或 `->`。

### 10.2 指针算术与数组

```jai
arr := int.[10, 20, 30, 40];
p := arr.data;        // *s64
p += 1;               // 前进一个元素（8 字节），指向 20
print("%\n", <<p);    // 20
```

- 指针加减以**元素大小**为单位，不是字节。
- `p[i]` 等价于 `<<(p + i)`。
- 指向数组的指针 `*[N]T` 与元素指针 `*T` 不同；`arr.data` 是元素指针。
- 数组的 `&arr` 得到 `*[N]T`，需要 `<<` 解引用后用下标。

### 10.3 分配与释放

```jai
x := alloc(100);           // *void，100 字节
defer free(x);

y := New(int);             // *int，清零
defer free(y);

arr := NewArray(10, int);  // *[10]int
defer free(arr);

buf: [16] u8;
p := *buf;                 // 栈数组地址，不能 free
```

| 接口 | 返回 | 说明 |
|---|---|---|
| `alloc(size, allocator=...)` | `*void` | 原始字节 |
| `free(p)` | — | 释放 |
| `New(T, allocator=...)` | `*T` | 单个对象，清零 |
| `NewArray(count, T, allocator=...)` | `*[count]T` | 数组，清零 |
| `realloc(p, new_size)` | `*void` | 调整大小 |
| `array_free(arr)` | — | 释放动态数组 |
| `Dynamic_New(T)` | `*T` | 运行期已知类型的 New |

- 所有分配默认走 `context.allocator`；可显式传 `allocator = temp` / 自定义分配器。
- 编译器不检查是否泄漏；可用 `MEMORY_DEBUGGER=true` 的泄漏报告。
- 堆内存不会自动释放；没有 GC、没有析构函数。

### 10.4 栈与堆

- 局部变量在栈上，离开作用域自动释放；把它们的地址带出作用域会产生悬空指针。
- 需要跨过程/跨帧存活的对象放堆上（`New`），并明确由谁 `free`。
- 大数组/大结构体优先堆，避免栈溢出。

```jai
make_person :: () -> *Person {
    p := New(Person);
    p.name = "Bob";
    return p;           // 调用者负责 free
}
```

### 10.5 空指针与常见错误

```jai
p: *int;
// print("%\n", <<p);   // 运行期崩溃
if p != null { print("%\n", <<p); }
```

- 结构体指针未初始化时是 null；访问字段前必须检查。
- `free(null)` 是安全的空操作。
- 释放后继续使用（use-after-free）是未定义行为；Jai 不会清除指针。

### 10.6 分配器接口

```jai
Allocator :: struct {
    proc: Allocator_Proc;
    data: *void;
}

Allocator_Proc :: #type (mode: Allocator_Mode, size: s64, old_size: s64,
                         old_memory: *void, allocator_data: *void) -> *void;
```

- `Allocator` 的默认值 `.{ }` 使用默认分配器（rpmalloc）。
- 可自定义分配器：实现 `Allocator_Proc`，把函数指针和用户数据放进 `Allocator`。
- `Allocator_Mode` 包含 `ALLOCATE`、`RESIZE`、`FREE`、`STARTUP`、`SHUTDOWN`、`IS_THIS_YOURS` 等。
- `get_capabilities(allocator)` 查询能力位。

---

## 11. 模块、作用域与导入

### 11.1 `#import`

```jai
#import "Basic";                 // 导入并把符号放入当前作用域
Math :: #import "Math";          // 导入并绑定模块常量，避免污染
```

- `#import "名字";` 在当前文件作用域引入模块的公开符号（Jai 的默认作用域近似「全部导出」）。
- `名字 :: #import "名字";` 把模块当作命名空间使用：`Math.sin(...)`、`Math.PI`。
- 模块名必须与文件/文件夹名匹配（大小写敏感）。
- 同一个模块被多个文件导入时只加载一次。
- 导入顺序无关；编译器多趟处理，不存在前向声明问题。

### 11.2 模块的两种形态

| 形态 | 例子 | 说明 |
|---|---|---|
| 单文件模块 | `Math.jai` | 文件名即模块名 |
| 目录模块 | `Basic/module.jai` | 目录名即模块名，`module.jai` 汇总 |

- 目录模块通常这样组织：

```jai
// Basic/module.jai
#import "Print.jai";
#import "String.jai";
#import "Memory.jai";
```

- 模块内部文件之间也可以用 `#load` 顺序拼接（见 11.4）。
- 编译器自带模块目录通常包含 `Basic`、`Math`、`String`、`Random`、`File`、`Thread`、`Compiler` 等；用户模块通过 `-import_dir` 或构建选项 `import_path` 指定。

### 11.3 导入的修饰形式

```jai
module :: #import, file "module1/module.jai";   // 只导入模块中的单个文件
module2 :: #import, dir "files/directory";      // 导入一个目录
#import, string "factorial :: (x: int) -> int { ... }";  // 把字符串当模块源码导入
```

- `#import, file` 只导入指定文件，不导入整个模块。
- `#import, dir` 常用于第三方库目录：`raylib :: #import,dir "../raylib/raylib";`。
- `#import, string` 把字符串字面量作为模块源码导入。

### 11.4 `#load`

```jai
#load "utils.jai";

#if OS == .WINDOWS {
    #load "windows.jai";
}
```

- `#load "文件"` 把文件内容**文本式**并入当前模块/作用域（类似 C 的 `#include`），不是独立模块。
- 被 `#load` 的文件与当前文件共享作用域，因此同名会冲突。
- `#load` 可放在顶层 `#if` 中，只有选中的分支才会解析加载；这对跨平台代码是必须的（否则非目标平台文件仍会被语法解析）。
- 文件名通常相对当前文件；`#load` 也支持 `,file` 等修饰。
- 文件内可以继续 `#import`。

### 11.5 `using` 导入

```jai
using Math;              // 把 Math 的符号导入当前作用域
using Math.Vector3;      // 导入单个类型
```

- 与 `#import "Math";` 效果相近，但 `using` 只作用于当前文件/作用域，且可以配合模块别名。
- 结构体的 `using` 字段与作用域 `using` 是同一个关键字，但语义不同（字段提升 vs 符号导入）。

### 11.6 模块参数 `#module_parameters`

模块可以声明编译期参数，有两种写法：

```jai
// 单个列表：声明程序级参数
#module_parameters (VERBOSE := false);

// 两个列表：第一个是「模块参数」（仅在本模块内有效），第二个是「程序参数」（全程序有效）
#module_parameters () (MEMORY_DEBUGGER := false, ENABLE_ASSERT := true);
```

导入时传参：

```jai
#import "Basic"()(MEMORY_DEBUGGER = true);
#import "Thread"()(DEBUG = true);
```

- 两列表形式中，第一个 `()` 是模块参数（作用域仅限模块内部；Basic 没有模块参数，所以为空）；第二个列表是程序参数，**导入后全程序都使用该值**。
- 导入时也必须写两对括号：`#import "模块"()(参数 = 值);`。
- 未显式设置时使用模块声明里的默认值。
- 参数是编译期常量，模块内可用 `#if` 据此裁剪代码（关闭断言、打开 leak 检测、打开锁序检查）。
- 参数声明形式为 `名字 := 默认值`（也可带类型/约束，如 `REPLACEMENT_INTERFACE: $I/interface ... = ...`）。

### 11.7 作用域指令

```jai
#scope_file;
private_helper :: () { ... }      // 只在当前文件可见

#scope_export;
public_helper :: () { ... }       // 导出给导入者（默认）

#scope_module;
module_helper :: () { ... }       // 只在当前模块内可见
```

- `#scope_file`：文件私有，类似 C 的 `static`。
- `#scope_module`：同一模块（目录）内共享，但不导出给外部导入者。
- `#scope_export`：显式标记导出（默认行为）。
- 指令作用于其后的声明，直到被另一个 `#scope_*` 改变。

### 11.8 Preload

- 编译器自动加载 `Preload` 模块，**不需要 `#import`**。
- 内容：基本类型、`Any`、`Type_Info` 家族、`Allocator`、`Context`、`Logger`、`Stack_Trace_Node`、`Temporary_Storage`、`Source_Code_Location`、`Array_View`、`Resizable_Array`、`For_Flags`、`OS`、`CPU`，以及 `memcpy` / `memset` / `memcmp` 等 intrinsic。
- `OS` 是编译期常量：`.WINDOWS`、`.LINUX`、`.MACOS`；`CPU`：`.X64`、`.ARM64`。

```jai
#if OS == .WINDOWS {
    ...
} else #if OS == .LINUX {
    ...
}
```

### 11.9 命名空间与重名规则

- Jai 的模块符号基本在一个**扁平的应用级命名空间**中合并；导入多个模块后，同名全局声明会冲突。
- 跨模块同名结构体/枚举/全局变量/常量/类型别名：编译错误，并给出两处声明位置（Dai 按此实现）。
- 跨模块同名过程：
  - 签名相同 → 冲突错误；
  - 签名不同 → 合法重载合并。
- 过程名与类型名/常量名同名：合法（不同类别）。
- 用模块别名（`Math :: #import "Math";`）可以显式限定，避免歧义。

### 11.10 循环依赖与加载顺序

- 模块之间允许循环 `#import`（编译器多趟处理），但结构体定义层面的循环依赖会报错。
- `#load` 的文件按文本顺序拼接，后加载的声明覆盖/冲突规则与同文件一致。
- 顶层 `#if` 可能需要多轮求解（条件里引用后面才解析的常量），编译器会自动重试。

---

## 12. 多态

### 12.1 类型参数 `$T`

```jai
convert :: (arg: $T) {
    print("% of type %\n", arg, type_of(arg));
}

convert(42);        // T = s64
convert(3.14);      // T = float32
```

- `$T` 在**参数表里定义**，在返回类型/过程体内直接写 `T`。
- 调用时根据实参推导具体类型，编译器为每个具体类型**烘焙一份专用代码**。
- 没有运行时类型分发；相同类型再次调用复用已编译版本。
- 同一个过程中 `$T` 只能定义一次；重复定义报 `is already defined as polymorphic variable`。

### 12.2 多个类型参数与复合类型

```jai
proc :: (a: $A, b: $B, c: $C) -> B, C { ... }

arr_sum :: (a: [] $T) -> T {
    result: T;
    for a result += it;
    return result;
}

my_swap :: (a: *$T, b: *T) {
    tmp := <<a;
    <<a = <<b;
    <<b = tmp;
}
```

- `[] $T`、`*$T`、`[$N] $T` 都可以推导。
- 推导是结构性的：过程体必须对推导出的 T 合法，否则在实例化时报错。
- 对 `$T` 的「权威参数」取决于 `$` 写在哪里；错误消息会说明是检查第几个实参时失败。

### 12.3 整数参数 `$N`

```jai
describe_array :: (x: [$N] $T) {
    print("An array of % items of type %\n", N, T);
}

map_static :: (a: [$N] $T, f: (T) -> T) -> [N] T {
    b: [N] T;
    for i: 0..N-1 b[i] = f(a[i]);
    return b;
}
```

- `$N` 是编译期整数值，可用于数组长度、循环边界、结构体字段。
- `N` 在过程体内是常量，`is_constant(N)` 为 true。

### 12.4 显式类型参数 `$T: Type`

```jai
make_dynamic_array :: ($T: Type, allocator: Allocator, capacity := 8) -> [..]T {
    arr: [..]T;
    arr.allocator = allocator;
    array_reserve(*arr, capacity);
    return arr;
}

arr := make_dynamic_array(int, temp);
```

- 当 T 无法从其他实参推导时，必须写成 `$T: Type` 并由调用方显式传类型。
- 也可以显式用于普通多态过程，提升可读性。

### 12.5 多态结构体

```jai
Vec :: struct ($T: Type, $N: s64) {
    values: [N] T;
}

Vec3 :: Vec(float, 3);
v: Vec3;
ps: Vec(int, 4);

TwoD :: struct (M: int = 3, N: int = 3) {
    array: [M][N] int;
}
twod: TwoD(N = 2);          // M=3, N=2
```

- 结构体参数必须是编译期常量，可以有默认值。
- 实例变量可以通过 `ps.T`、`twod.M` 访问参数（编译期值，不是运行期字段）。
- 递归泛型可以工作：

```jai
Node :: struct (T: Type) {
    value: T;
    prev: *Node(T);
    next: *Node(T);
}
```

- `type_of(ps) == Vec` 不成立，必须写 `Vec(int, 4)`。

### 12.6 类型约束 `$T/Base` 与 `$T/interface`

```jai
Hash_Table :: struct (K: Type, V: Type, N: int) {
    keys: [N] K;
    values: [N] V;
}

proc1 :: (table: Hash_Table($K, $V, $N), key: K, value: V) { }  // 精确匹配
proc2 :: (table: $T/Hash_Table, key: T.K, value: T.V) { }       // 结构包含
proc3 :: (table: $T, key: T.K, value: T.V) { }                  // 只要有成员
proc4 :: (table: Hash_Table, key: table.K, value: table.V) { }  // 隐式多态
```

- `$T/Base`：要求实参类型**结构上包含** Base 的字段（可以通过 `using base: Base;` 实现），不要求类型身份完全相同。
- `$T/interface X`：鸭子类型，只要求字段存在且类型兼容：

```jai
Matchable :: struct { name: string; color: Color; }

discuss :: (x: $T/interface Matchable) {
    print("% %\n", x.name, x.color);
}
```

- `$T` 仍推导为具体类型（如 `Thing`），不是接口类型；没有虚表、没有运行期派发。
- 方法/行为协议需要自己用结构体 + 函数指针模拟。

### 12.7 `#bake_constants` 与 `#this`

```jai
display_xy :: (v: $T) { print("% %\n", v.x, v.y); }
baked1 :: #bake_constants display_xy(T = Vector2);   // 固定为非多态版本
baked1(v2);   // 传 Vector3 报 incompatible structs

random :: () -> $T { ... }
random_s32 :: #bake_constants random(T = s32);
```

- `#bake_constants` 在编译期固定多态参数，生成一个具体实例。
- 当返回类型是 `$T` 而无法从参数推导时，必须用 `#bake_constants` 指定。
- 结构体内可以用 `#this` 把自身类型烘焙进成员过程：

```jai
printer :: (x: $T) { print("%\n", x); }

Poly :: struct (T: Type, N: int) {
    values: [N] T;
    pointer: *#this;
    proc :: #bake_constants printer(T = #this);
}
```

- `#this` 在结构体定义内指当前实例化后的类型；`printer(T = #this)` 让每个实例化拥有自己的 `proc`。

### 12.8 `#modify`：编译期修正类型

```jai
proc1 :: (a: $T)
#modify {
    T = s64;
    return true;
}
{
    print("a is %, type is %\n", a, T);
}

Holder :: struct (N: int, T: Type)
#modify { if N < 8 N = 8; return true; }
{
    values: [N] T;
}
```

执行顺序：

1. 从实参匹配出 `T`；
2. 执行 `#modify` 块（此时 `T` **不是常量**，可改写）；
3. 返回 `bool`：true 接受，false 产生编译错误。

- 可返回 `(bool, string)` 附带错误消息：`return false, "T must be ENUM";` → `Error: #modify returned false: T must be ENUM`。
- 可调用返回 bool 的过程：`#modify { return do_something(T); }`。
- 可用于：类型归一化、拒绝不支持的组合、修正返回类型、解决重载歧义、结构体参数约束。
- 典型：两个多态重载对数组实参都匹配，给其中一个加 `#modify` 在编译期拒绝数组。
- `#modify` 写在参数表之后、函数体/结构体体之前。

### 12.9 多态的边界

- 没有运行期泛型、反射式实例化；类型必须在编译期确定。
- 不能捕获外层变量（无闭包）。
- 无类型字面量 `.{...}` 不能为 `$T` 提供类型，报「Attempt to match a literal, without a type designation, to a polymorphic variable」。
- 每个类型组合都会生成一份代码；滥用会显著增加编译时间和二进制体积。
- `#procedure_of_call` 可以取得一次调用将被实例化成的过程类型，而不实际调用：

```jai
p :: #procedure_of_call add(1, 2);
print("%\n", type_of(p));   // procedure (s64, s64) -> s64
```

---

## 13. 运算符重载

### 13.1 语法

```jai
Vector3 :: struct { x, y, z: float; }

operator + :: (a: Vector3, b: Vector3) -> Vector3 {
    return .{a.x + b.x, a.y + b.y, a.z + b.z};
}

operator * :: (a: Vector3, k: float) -> Vector3 #symmetric {
    return .{a.x * k, a.y * k, a.z * k};
}
```

- 形式：`operator 记号 :: (参数) -> 返回类型 { ... }`。
- 可重载：`+ - * / += -= *= == != << >> & | [] % ^ <<< >>>`，以及 `[]=`、`*[]`、`*=` 等索引/复合形式。
- **不能重载 `=` 和 `New`**。
- 运算符重载本质上就是同名过程；可以显式调用：

```jai
operator +(a, b);
operator -(d, e);
Basic.operator-(a, b);
```

### 13.2 自动配套运算符

- 定义 `operator ==` 自动获得 `!=`。
- 定义 `operator +` 自动获得 `+=`。
- 定义 `operator []` 和 `operator []=` 后，`o[i] = v`、`o[i] += v`、`o[i] *= v` 等**所有复合赋值**都可用。
- `operator []=` 的接收者通常写 `*Obj`。
- `operator *[]` 返回元素指针，使 `*o[i]` 可取地址/修改。
- 复合赋值运算符的接收者可以写成值，编译器会按需取地址（book 的 `p *= 100` 示例）。

### 13.3 索引三件套

```jai
operator []  :: (obj: Obj, i: int) -> int      { return obj.array[i]; }
operator []= :: (obj: *Obj, i: int, item: int) { obj.array[i] = item; }
operator *[] :: (obj: *Obj, i: int) -> *int    { return *obj.array[i]; }
```

- 读：`o[i]` 调 `[]`。
- 写：`o[i] = v` 调 `[]=`。
- 取元素地址：`*o[i]` 调 `*[]`。
- 没有 `operator .`（不能重载成员访问）。

### 13.4 `#symmetric`

```jai
operator * :: (a: Vector3, k: float) -> Vector3 #symmetric { ... }

v * 2.0;    // 直接匹配
2.0 * v;    // #symmetric 允许交换实参后匹配
```

- 仅表示「允许交换左右操作数」，不是代数证明。
- 对 `==` / `!=`、`+`、`*` 等对称运算有意义；`-`、`/` 通常不该用。

### 13.5 `#poke_name`：跨模块注入重载

```jai
using Hash_Table :: #import "Hash_Table";
#poke_name Hash_Table operator==;

Math :: #import "Math";
#poke_name Math dot_product;
```

- 把当前文件定义的过程/运算符加入另一个模块的重载集合。
- 用于为第三方类型补 `operator==`，或给已有模块增加重载。
- 会改变该模块全局可见的重载集，谨慎使用。

### 13.6 限制与建议

- 运算符重载应限制在数学/容器语义，避免自定义 `+` 表示「发送消息」之类。
- 重载解析仍按参数类型进行；歧义时报 `Procedure call matches multiple possible overloads`。
- 运算符过程可以是多态的（如 `operator == :: (a: $T, b: T) -> bool`），但要小心无限递归。
- 运算符过程也是普通过程，可以被 `#bake_arguments`、`inline` 等修饰。

---

## 14. Context 与临时存储

### 14.1 Context 是什么

`Context` 是一个**每个线程独立**、贯穿调用栈的隐式上下文。每个普通过程都隐式带一个 `context` 指针（`#c_call` 过程除外），`alloc`、`log`、`assert`、临时存储等都从它取配置（Dai 用全局 `context` 变量模拟，差异见 24.2）。

Preload 中的关键字段（`Context_Base`，book 25.1）：

```jai
Context_Base :: struct {
    context_info:  *Type_Info_Struct;
    thread_index:  u32;
    allocator      := Allocator.{__default_allocator_proc, null};

    logger         := default_logger;
    logger_data:   *void;
    log_source_identifier: u64;
    log_level:     Log_Level;

    temporary_storage: *Temporary_Storage;
    dynamic_entries: [16] Dynamic_Context_Entry;
    num_dynamic_entries: s32;

    stack_trace: *Stack_Trace_Node;
    assertion_failed := default_assertion_failed;
    handling_assertion_failure := false;
}
```

- 线程创建时各自复制/初始化一份 Context。
- `context` 在过程体内可直接访问：`context.allocator`、`context.temporary_storage`。
- 上下文扩展字段（通过 `#add_context` 加入）只能通过 `context.名字` 访问，不会进入普通标识符作用域。

### 14.2 `push_context`

```jai
new_context: Context;
new_context.allocator.proc = my_allocator_proc;
new_context.allocator.data = null;

push_context new_context {
    // 这段代码使用 new_context
    x := alloc(100);       // 走 my_allocator_proc
}
// 离开块后恢复原 context
```

- `push_context 表达式 { ... }` 在整个代码块内切换上下文，块结束自动恢复。
- 省略表达式时写成 `push_context { ... }`：压入**当前上下文的副本**。块内对 `context` 的修改生效，块尾恢复原值：

```jai
context.log_source_identifier = 7;
push_context {
    context.log_source_identifier = 42;
    print("%\n", context.log_source_identifier);   // 42
}
print("%\n", context.log_source_identifier);       // 7
```

- 要在默认 Context 基础上改字段，先复制：`new_context := context;`。
- 注意：`new_context: Context;` 的局部变量会带上默认 `allocator`、`logger`，但 `temporary_storage` 仍为 `null`；需要临时存储时先复制当前上下文（`new_context := context;`）或显式设置。跨线程回调更稳妥的写法是保存 Jai 侧的 `#Context` 再恢复（见下面的 `push_context, defer_pop;`）。
- `push_context, defer_pop;` 是「压入当前上下文、过程结束时自动弹出」的简写，常用于 `#c_call` 回调：

```jai
saved_context: #Context;

main :: () {
    saved_context = context;      // Jai 侧先保存一份完整上下文
    register_callback(cb);        // 传给 C 的是 cb 的 __c_abi thunk
}

cb :: (x: s32) #c_call {
    push_context, defer_pop;      // 压入当前上下文，过程结束时弹出
    context = saved_context;      // 恢复 Jai 侧保存的上下文
    log("cb %", x);
}
```

- `push_context` 也是 `#c_call` 过程里调用 Jai 原生过程的唯一方式：

```jai
logger_callback :: (level: u16, text: *u8, ctx: *void) #c_call {
    new_context := context;
    push_context new_context {
        print("in callback\n");
    }
}
```

> Dai 现状：`#c_call` 回调注册到 C 侧时，实际使用的是编译器生成的 `__c_abi` thunk，不是过程的 Jai ABI 本体；两者不要混用。

### 14.3 `#add_context`

```jai
#add_context this_is_the_way := true;

main :: () {
    if context.this_is_the_way  print("yes\n");
    // if this_is_the_way ...    // 错误：Undeclared identifier
}
```

- 在模块层为所有 Context 增加一个字段，带默认值。
- 必须通过 `context.` 访问。
- 适合放模块级全局配置（日志级别、格式化风格、栈检查基准等）。
- 动态字段只有 16 个槽位（`dynamic_entries`），book 未说明溢出行为。

### 14.4 `push_allocator`

```jai
push_allocator(temp) {
    s := tprint("temporary: %", 42);
}
// 离开块后恢复原来的 allocator
```

- 在作用域内改变 `context.allocator`，离开作用域恢复。
- 可传 `Allocator` 值，也可传 `分配器过程, 用户数据` 两个参数。
- 与 `push_context` 的区别：只改 allocator，不动其他上下文配置。

### 14.5 临时存储 `temp`

```jai
s := tprint("Hello %!", "world");     // 分配在 temp
defer reset_temporary_storage();       // 通常每帧末重置

arr: [..]int;
arr.allocator = temp;
for 1..10 array_add(*arr, it);
```

- `temp` 是 `__temporary_allocator` 的缩写，指向当前 Context 的 `Temporary_Storage`。
- 线性 bump 分配，**不能单独 free**；只能整体 reset。
- `reset_temporary_storage()` 让占用归零，之前分配的所有指针立即失效。
- 常用 API（Basic 模块）：`tprint`、`talloc_string`、`temporary_alloc`、`reset_temporary_storage`、`auto_release_temp`。
- `auto_release_temp` 记录当前 mark，作用域结束时把 mark 设回，批量释放这段期间的分配。
- 容量耗尽时：debug 构建可能回退到普通堆分配；release 构建可能崩溃。不要依赖溢出。
- 适合：每帧临时字符串、临时数组、解析中间结果。

### 14.6 内存泄漏检测

```jai
#import "Basic"()(MEMORY_DEBUGGER = true);

main :: () {
    x := alloc(100);
    // free(x);
    report := make_leak_report();
    for report.sorted_summaries print("%\n", <<it);
    log_leak_report(report);
}
```

- 打开后挂钩 `alloc` / `free` / `realloc`，记录分配点与调用栈。
- 程序会变慢，只用于排查。
- 报告包含 `count`、`bytes`、`alloc_site_trace`、`allocator_proc`、`group_info`。
- `this_allocation_is_not_a_leak(ptr)` 用于全局数据等「故意不释放」的对象。

### 14.7 日志与栈回溯

```jai
log("health is %", health);                       // 自动换行
log("custom", flags = Log_Flags.NONE);

print_stack_trace(context.stack_trace);
node := context.stack_trace;
while node != null {
    print("% %\n", node.info.name, node.line_number);
    node = node.next;
}
```

- `log` 是 Basic 模块过程，签名带 `loc := #caller_location`，把格式化结果送到 `context.logger`。
- `context.stack_trace` 是调用栈链表；`build_options.stack_trace = false` 可关闭（提升性能）。
- 节点字段：`info`、`line_number`、`call_depth`、`hash`、`next`；`info` 可能为 null。
- `pack_stack_trace()` 复制栈，便于延迟分析。

### 14.8 `#no_context`

```jai
write_string :: (s: string) #no_context { ... }
```

- 告诉编译器该过程不接收 Context 参数。
- 用于极底层运行时函数、`#c_call` 导出函数、不能依赖上下文的代码。
- 代价：过程内不能使用 `alloc`、`log`、`print` 等依赖 Context 的功能。

---

## 15. 元编程

Jai 元编程的核心思想：**编译期可以执行任意用户代码，并操作程序的 AST/源码**。四类能力：

1. 编译期执行：`#run`
2. 编译期条件编译：`#if` / `#ifx`
3. 代码/字符串插入：`#insert`、`#code`
4. 宏展开与 AST 操作：`#expand`、`for_expansion`、`#modify`、`compiler_get_nodes`

### 15.1 `#run`

```jai
#run proc1();                  // 只执行
result := #run proc2();        // 结果作为运行期变量初值
PIA :: #run compute_pi();      // 结果作为编译期常量

#run {
    print("only at compile time\n");
    n := 108;
}

#run main();                   // 把整个程序在编译期跑一遍
```

规则与限制：

- `#run` 可作用于一条语句、一个代码块、一个过程调用或表达式。
- 编译期执行使用编译器内置的**字节码解释器**；它可动态加载 DLL 查符号，但不能做 FFI（`#run` 中不能调用 `#foreign` 过程）。
- `#run` 可以读写全局变量，但**输出可执行文件时全局变量默认被重置为默认值**：

```jai
globvar := 0;
#run { globvar = 108; }
main :: () { print("%\n", globvar); }   // 0
```

- 要保留编译期写入的值，声明时加 `#no_reset`：

```jai
#no_reset globvar2 := 0;
#run { globvar2 = 108; }
main :: () { print("%\n", globvar2); }  // 108
```

- 常量（`::`）本身就会被烘焙，不需要 `#no_reset`。
- `#run` 在多态过程中**按类型实例化执行一次**，不是每次调用执行。
- 编译是多线程的，`#run` 的执行顺序不保证。
- 编译期返回结构体/多维数组时，含指针或无法在编译期/运行期之间保持的值可能出问题，可配合 `#no_reset`。
- 不能在 `#run` 里用普通过程调用初始化 `::` 常量，必须写 `#run`：

```
Error: Declaration claims to be constant, but uses an expression that is not constant.
```

### 15.2 `#compile_time`

```jai
print("%\n", #compile_time);    // 编译期 true，运行期 false
if #compile_time { #run print("compile time\n"); }
```

- 编译期为 true，运行期为 false。
- **不能当常量使用**：`X :: #compile_time;` 不合法，也不能用于 `#if` 条件。
- 用于同一过程在编译期/运行期走不同路径。

### 15.3 `#if` 与 `#ifx`

```jai
#if OS == .WINDOWS {
    ...
} else #if OS == .LINUX {
    ...
} else {
    ...
}

name := #ifx OS == .WINDOWS then "Windows"; else "Other";
```

- 条件必须是编译期常量（`is_constant` 为 true）；`#run` 的结果也可以。
- 条件为假的分支**根本不编译**，但仍必须语法正确。
- `#if` / `else` 块**不建立作用域**：块内声明会泄漏到外层。
- 只写 `else`，没有 `#else`。
- 可用于枚举成员、结构体字段、`#load`、`#import`：

```jai
Log_Mode :: enum {
    NONE;
    #if ENABLE_EXTRA_MODES {
        VERY_VERBOSE;
        TOP_SECRET;
    }
}

Person :: struct {
    name: string;
    #if IS_PATIENT  disease := "common cold";
}
```

- 编译期三元表达式是 `#ifx`，与运行期 `ifx` 不同；两者不要混用。
- 顶层 `#if` 中引用的常量可能尚未解析，编译器会多轮求值。

### 15.4 `#insert`

#### 插入字符串

```jai
a := 1;
b := 2;
#insert "c := a + b;";
print("%\n", c);              // 3

d :: "add(42, 8);";
x := 1 - #insert d;           // 表达式位置也可插入
```

- 插入的字符串被当作 Jai 代码解析并做类型检查。
- `#insert` **不建立作用域**：插入的声明进入当前作用域。
- 多行代码用 `#string`：

```jai
my_code :: #string END
  a += 100;
  b += 100;
END;
#insert my_code;
```

#### 插入编译期生成的字符串

```jai
gen_code :: (v: int) -> string {
    return tprint("x *= %;", v);
}

#insert #run gen_code(3);
```

- `#insert #run 表达式`：先在编译期算出字符串，再作为代码插入。
- 因此可以在编译期生成任意源码。

#### `#insert -> string`

```jai
Matrix :: struct (N: int) {
    items: [N*N] float;
    #insert -> string {
        builder: String_Builder;
        defer free_buffers(*builder);
        for i: 0..N-1 {
            print_to_builder(*builder, "items[%1*%1 + %1] = 1;\n", i);
        }
        return builder_to_string(*builder);
    }
}
```

- `#insert -> string { ... }` 是 `#insert #run () -> string { ... }();` 的简写。
- 常用于在多态结构体内部按参数生成字段。
- 生成的代码可在 `.build/.added_strings_w2.jai` 中查看，这是调试 `#insert` 的首选手段。

#### `#insert,scope`

```jai
bubble_sort :: (arr: [] $T, compare_code: Code) #expand {
    for 0..arr.count-1 {
        for i: 1..arr.count-1 {
            a := arr[i-1];
            b := arr[i];
            if !(#insert,scope() compare_code) {
                // 交换
            }
        }
    }
}
```

- `#insert,scope() code` 把 code 插入当前处，但**按 code 原本所在作用域解析标识符**，而不是调用点。
- 上例中 `compare_code` 里的 `a`、`b` 能绑定到宏内部局部变量。
- 参数必须是编译期常量 `Code`。
- 曾用名 `#insert_internal`。

### 15.5 `Code` 与 `#code`

```jai
code1 :: #code { x += 7; };
code2 :: #code a := Vector3.{1,2,3};
code3 :: #code (a < b);
```

- `#code` 把一段源码变成 `Code` 值，不做求值。
- `Code` 可以是代码块、声明、表达式。
- `Code` 可以取类型：

```jai
what_type :: ($c: Code) {
    T :: c.type;
    print("T is %\n", T);
}
what_type(2 + 3 + 4);      // s64
```

- `Code` 可作为宏参数、`#insert` 的输入、AST 操作的输入。

### 15.6 宏 `#expand`

```jai
maxm :: (a: int, b: int) -> int #expand {
    if a > b then return a;
    return b;
}
```

- 在参数表之后、函数体之前加 `#expand`，过程变成宏。
- 调用方式与普通过程相同。
- 宏体在调用点展开，然后作为普通代码编译。

#### 卫生性与反引号

```jai
macro1 :: () #expand {
    a := "local";
    print("outer a is %\n", `a);
    `a += 10;
}

a := 0;
macro1();
print("%\n", a);      // 10
```

- 宏内普通声明的 `a` 是宏局部变量，不会污染调用者。
- `` `a `` 表示「引用调用者作用域里的 a」；读取/修改的都是外层变量。
- 外层不存在同名变量时报 `Error: Undeclared identifier 'a'.`，并附 `Info: While expanding macro 'macro1' here...`。
- 反引号只向上查找一层；嵌套宏里的反引号只能找到直接外层。
- 也可以用参数避免反引号。

#### 嵌套与递归

```jai
macro3 :: () #expand {
    nested_macro :: () #expand { print("nested\n"); }
    nested_macro();
}

factorial :: (n: int) -> int #expand {
    #if n <= 1 return 1;
    else return n * factorial(n - 1);
}
```

- 宏内可以定义宏，但**必须先定义后调用**。
- 递归宏必须用 `#if` 而不是普通 `if`，否则无限展开：

```
Error: Too many nested macro expansions. (The limit is 1000.)
```

- 宏展开上限 1000 层。

#### 宏中的 `defer` / `return`

- 普通 `defer` 作用域是宏展开块。
- `` `defer `` 把作用域提升到调用者。
- `` `return `` 直接从调用者过程返回：

```jai
macron :: () -> int #expand {
    if `a < `b {
        `return "backtick return\n";
    }
    return 1;
}
```

#### 宏参数 `Code` 与 `#insert`

```jai
macroi :: (c: Code) #expand {
    #insert c;
    #insert c;
    #insert c;
}
```

- 宏参数可以声明为 `Code`，由编译器把实参源码捕获成 `Code`。
- `#insert c` 把代码插入当前处。

### 15.7 `for_expansion`

见 6.4.4。要点回顾：

- 签名 `(容器, body: Code, flags: For_Flags) #expand`。
- 循环变量用反引号注入：`` `it ``、`` `it_index ``。
- `#insert body` 插入用户循环体。
- 可用 `for :名字 容器 {}` 选择展开宏，`for :名字 值, 索引: 容器 {}` 重命名变量。

### 15.8 `#modify`

见 12.8。要点回顾：

- 写在参数表之后、体之前，编译期执行。
- 先推导类型，再执行 `#modify`，此时类型参数可改写。
- 返回 `bool` 或 `(bool, string)`；false 报编译错误。
- 用于类型归一化、拒绝组合、修正返回类型、解决重载歧义。

### 15.9 `#type` 与变体类型

```jai
my_proc_type :: #type (int) -> int;
assert(type_of(my_proc) == my_proc_type);

Handle    :: #type,distinct u32;
Filename  :: #type,isa string;
Velocity3 :: #type,isa Vector3;
```

- `#type` 告诉编译器「后面的语法是类型字面量」，用于过程类型、C 回调、变体。
- `#type,distinct T`：新类型，与 T 不隐式互转，但可做数值运算；需要 `cast(Handle)` 或 `xx`。
- `#type,isa T`：可隐式转成 T；不同 isa 变体之间仍不能互转。
- 反射：`cast(*Type_Info) Handle` 的 `.type` 是 `VARIANT`，`variant_of` 给出底层类型和大小。
- 普通别名 `HandleA :: u32;` 与 `u32` 是同一类型，可自由互转。

### 15.10 反射与类型表

```jai
table := get_type_table();      // Compiler 模块，[] *Type_Info
```

- `_type_table` 在编译期填充，被引用的类型信息会写进可执行文件。
- `get_type_table()` 只能在编译期调用。
- `type_info(T)` 返回编译期可用的具体类型信息指针。
- `Type_Info_Struct.members` 可遍历字段；每个成员有 `name`、`type`、`flags`、`notes`。
- 构建选项 `runtime_storageless_type_info` 可裁剪运行期类型信息。

示例：按字段名生成代码

```jai
for_each_member :: ($T: Type, format: string) -> string {
    builder: String_Builder;
    defer free_buffers(*builder);
    struct_info := cast(*Type_Info_Struct) T;
    for struct_info.members {
        if it.flags &.CONSTANT continue;
        print_to_builder(*builder, format, it.name);
    }
    return builder_to_string(*builder);
}

serialize_structure :: (s: $T, builder: *String_Builder) -> success: bool {
    #insert #run for_each_member(T, "if !serialize(s.%1, builder) return false;\n");
    return true;
}
```

### 15.11 AST 操作

```jai
compiler_get_nodes :: (code: Code) -> (root: *Code_Node, expressions: [] *Code_Node) #compiler;
compiler_get_code  :: (root: *Code_Node) -> Code #compiler;
```

```jai
code :: #code a := Vector3.{1,2,3};

#run {
    root, exprs := compiler_get_nodes(code);
    builder: String_Builder;
    print_expression(*builder, root);
    for expr, i: exprs {
        print("[%] % %\n", i, expr.kind, expr.node_flags);
    }
}
```

- `#compiler` 表示该过程只能在编译期调用，直接操作编译器内部。
- `root` 是根表达式，`expressions` 是所有子表达式的扁平列表。
- `Code_Node` 有 `kind`、`node_flags`；具体节点类型有 `Code_Literal`、`Code_Procedure_Call`、`Code_Identifier` 等。
- 可以原地修改 AST，再用 `compiler_get_code` 序列化回 `Code`：

```jai
comptime_modify :: (code: Code) -> Code {
    root, expressions := compiler_get_nodes(code);
    for expr: expressions {
        if expr.kind == .LITERAL {
            literal := cast(*Code_Literal) expr;
            if literal.value_type == .NUMBER {
                literal._s64 *= 2;
            }
        }
    }
    return compiler_get_code(root);
}
```

- `print_expression` 来自 `Program_Print` 模块。

### 15.12 调用点源码 `#caller_code`

```jai
get_variable_name :: (thing: int, call := #caller_code) -> string #expand {
    node := cast(*Code_Procedure_Call) compiler_get_nodes(call);
    builder: String_Builder;
    print_expression(*builder, node.arguments_unsorted[0].expression);
    return builder_to_string(*builder);
}
```

- `#caller_code` 作为默认参数时，被设为调用该宏的那次过程调用的 `Code`。
- 可用来实现 `debug_print(x)` 打印表达式文本。

### 15.13 源位置指令

```jai
print("file %, line %\n", #file, #line);
print("dir %\n", #filepath);

loc := #location(code);
print("%:%\n", loc.fully_pathed_filename, loc.line_number);

add :: (x: int, y: int, loc := #caller_location) -> int {
    print("called from line %\n", loc.line_number);
    return x + y;
}
```

- `#file`：当前完整文件路径。
- `#line`：当前行号。
- `#filepath`：当前文件所在目录。
- `#location(code)`：给定 `Code`，返回 `Source_Code_Location`。
- `#caller_location`：调用点位置，常作默认参数。
- 路径统一使用 `/`，Windows 亦然。

### 15.14 `#placeholder` 与构建期注入

```jai
#placeholder TRUTH;

#run {
    #import "Compiler";
    add_build_string("TRUTH :: true;", -1);
}

main :: () {
    print("% %\n", TRUTH, is_constant(TRUTH));   // true true
}
```

- `#placeholder 名字;` 预告一个符号将由编译期生成。
- `add_build_string(code, workspace)` 把字符串作为代码加入构建；`-1` 表示当前工作区。
- `add_build_file(path, workspace)` 加入源文件。

### 15.15 `#assert` / `#dump` / `#deprecated`

```jai
#assert condition "message";     // 编译期断言，message 可省略
#assert((M & (M - 1)) == 0);

add :: (n: int, m: int) -> int #dump { return n + m; }

old :: () #deprecated "use new() instead" { ... }
```

- `#assert` 失败报 `Error: Compile-time assertion failed. "..."`。
- `assert` 是运行期库过程，`#assert` 是编译期指令，两者不同。
- `#dump` 把过程的字节码打印到编译输出（配合 `-debugger` 可单步）。
- `#deprecated` 在调用点产生警告。

### 15.16 `#exists`

- book 与 Wiki 正文均未给出 `#exists` 的语法或示例。
- 不要按其他语言/其他 Jai 版本的用法臆测；本文标注为「未验证」。

### 15.17 编译期执行的实践建议

- 用 `#run assert(cond)` 做编译期检查，比运行期断言更早暴露问题。
- 用 `#run` 预计算大表（三角函数表、查找表、哈希），把结果烘焙成常量。
- 用 `#insert -> string` 生成样板代码（序列化、SOA、反射）。
- 用宏包装重复模式，但不要把宏当普通函数用；宏最难调试。
- 调试 `#insert`：查看 `.build/.added_strings_w2.jai`。
- 调试宏：`-debug_for` 允许单步进入 `for_expansion`；`-debugger` 调试编译期崩溃。

---

## 16. 编译期指令总表

> 「时机」列：编译期 / 解析期 / 运行期。标「编译期」的通常不能出现在运行期表达式位置。

### 16.1 导入与模块

| 指令 | 示例 | 说明 |
|---|---|---|
| `#import` | `#import "Basic";` | 导入模块 |
| `#import` 表达式 | `Math :: #import "Math";` | 绑定模块常量 |
| `#import, file` | `#import, file "a.jai";` | 只导入模块中的单个文件 |
| `#import, dir` | `#import, dir "lib";` | 按目录导入 |
| `#import, string` | `#import, string "code";` | 按字符串导入 |
| `#load` | `#load "a.jai";` | 文本并入当前模块 |
| `#module_parameters` | `#module_parameters (A := 1);` | 声明模块/程序参数（单列表） |
| `#module_parameters` | `#module_parameters () (A := 1);` | 模块参数 + 程序参数（双列表） |
| `#scope_file` | `#scope_file;` | 后续声明文件私有 |
| `#scope_module` | `#scope_module;` | 后续声明模块内可见 |
| `#scope_export` | `#scope_export;` | 后续声明导出 |
| `#add_context` | `#add_context x := 1;` | 扩展 Context 字段 |

### 16.2 编译期执行与条件

| 指令 | 示例 | 说明 |
|---|---|---|
| `#run` | `#run f();` | 编译期执行 |
| `#run` 表达式 | `X :: #run f();` | 烘焙常量 |
| `#compile_time` | `if #compile_time { ... }` | 编译期 true / 运行期 false |
| `#no_reset` | `#no_reset g := 0;` | 保留编译期写入的全局值 |
| `#if` | `#if OS == .WINDOWS { } else { }` | 条件编译，不建作用域 |
| `#ifx` | `#ifx C then a else b` | 编译期三元 |
| `#assert` | `#assert cond "msg";` | 编译期断言 |
| `#exists` | —— | book/Wiki 未覆盖（未验证） |

### 16.3 代码生成与插入

| 指令 | 示例 | 说明 |
|---|---|---|
| `#insert` | `#insert "x := 1;";` | 插入字符串代码，不建作用域 |
| `#insert #run` | `#insert #run gen();` | 插入编译期生成的字符串 |
| `#insert -> string` | `#insert -> string { ... }` | 函数体生成源码 |
| `#insert -> Code` | `#insert -> Code { ... }` | 生成 Code |
| `#insert,scope()` | `#insert,scope() code;` | 按 code 原作用域解析 |
| `#code` | `code :: #code { ... };` | 捕获源码为 `Code` |
| `#expand` | `f :: () #expand { }` | 声明宏 |
| `#placeholder` | `#placeholder NAME;` | 预告编译期生成的符号 |
| `#modify` | `... #modify { return true; }` | 编译期修正多态参数 |
| `#bake_arguments` | `#bake_arguments f(a=1)` | 固定部分实参 |
| `#bake_constants` | `#bake_constants f(T=int)` | 固定类型参数 |
| `#caller_code` | `call := #caller_code` | 调用点源码 |
| `#caller_location` | `loc := #caller_location` | 调用点位置 |
| `#compiler` | `f :: () #compiler` | 只能编译期调用 |

### 16.4 类型与位置

| 指令 | 示例 | 说明 |
|---|---|---|
| `#type` | `T :: #type (int) -> int;` | 类型字面量 |
| `#type,distinct` | `Handle :: #type,distinct u32;` | 不透明新类型 |
| `#type,isa` | `Name :: #type,isa string;` | 可隐式上转的变体 |
| `#file` | `#file` | 当前文件路径 |
| `#line` | `#line` | 当前行号 |
| `#filepath` | `#filepath` | 当前目录 |
| `#location` | `#location(code)` | Code 的位置 |
| `#align` | `x: [16]u8 #align 64;` | 对齐 |
| `#no_padding` | `S :: struct { ... } #no_padding` | 禁止填充 |
| `#place` | `#place a;` | union 字段占位 |
| `#overlay` | `#overlay m;` | 字段叠加 |
| `#specified` | `E :: enum u16 #specified { }` | 强制显式枚举值 |
| `#complete` | `if #complete e == { ... }` | 要求枚举分支完整 |
| `#through` | `#through;` | case 穿透 |
| `#no_abc` | `f :: () #no_abc` | 关闭数组边界检查 |
| `#type_info_none` | `S :: struct #type_info_none` | 不生成类型信息 |

### 16.5 过程与外部接口

| 指令 | 示例 | 说明 |
|---|---|---|
| `#must` | `f :: () -> int #must` | 返回值必须使用 |
| `#intrinsic` | `memcpy :: (...) #intrinsic;` | 编译器内建 |
| `#c_call` | `f :: () #c_call` | C 调用约定 |
| `#foreign` | `f :: () #foreign lib;` | 外部符号 |
| `#foreign` 重命名 | `f :: () #foreign lib "c_name";` | 指定 C 符号名 |
| `#system_library` | `libc :: #system_library "libc";` | 系统库 |
| `#library` | `lz4 :: #library "liblz4";` | 用户动态库 |
| `#library,no_static_library` | `d :: #library,no_static_library "d";` | 只有动态库 |
| `#cpp_method` | `f :: () #cpp_method #foreign lib "mangled";` | C++ 成员函数 |
| `#program_export` | `#program_export f :: () {}` | 导出符号 |
| `#program_export "main"` | `#program_export "main"` | 导出为 C main |
| `#elsewhere` | `f :: () #elsewhere lib;` | 实现在别处 |
| `#no_context` | `f :: () #no_context` | 不使用 Context |
| `#runtime_support` | `f :: () #runtime_support` | 标记运行时支持过程 |
| `#dump` | `f :: () #dump { }` | 打印字节码 |
| `#deprecated` | `f :: () #deprecated "msg"` | 弃用警告 |

### 16.6 内联汇编

| 指令 | 示例 | 说明 |
|---|---|---|
| `#asm` | `#asm { mov a:, 1; }` | 内联汇编块 |
| `#asm FEAT` | `#asm AVX2 { ... }` | 指定 CPU 特性 |
| `#bytes` | `#bytes 0x90;` | 直接嵌入机器码字节（book 仅一句定义） |

---

## 17. 内联汇编

### 17.1 基本形式

```jai
#asm {
    add count, 17;
}
```

- 语法：`助记符 操作数, 操作数, ...`，助记符与 Intel/AMD 一致。
- `#asm` **不建立新作用域**：外层 Jai 变量在块内可见、可修改。
- 块内声明的寄存器变量对 Jai **不可见**，也不能在 Jai 里重复声明同名变量。
- 仅支持 x86-64；**不支持跳转、分支、`nop`、函数调用**（没有 goto/jump/call）。
- 汇编块和接收 `__reg` 的宏都不返回值；需要返回值时在外面 `return`。

### 17.2 寄存器变量与尺寸后缀

```jai
#asm {
    var1: gpr;          // 显式声明为通用寄存器
    mov.q var1, 17;     // 64 位
    mov var2:, 10;      // 隐式声明并赋值
    add count, var1;
}
```

尺寸后缀挂在**助记符**上：

| 后缀 | 宽度 |
|---|---|
| `.b` | 8 位 |
| `.w` | 16 位 |
| `.d` | 32 位 |
| `.q` | 64 位（标量默认） |
| `.x` | 128 位（SSE） |
| `.y` | 256 位（AVX） |
| `.z` | 512 位（AVX-512F） |

```jai
mov.b b1:, 255;
mov.b b2:, -127;
mov.w w1:, 65535;
mov.d d1:, 4294967295;
mov.q q3:, 18446744073709551615;
mov.d f1:, 133.247;      // 浮点立即数
```

- 立即数超出后缀位宽报 `Error: A matching instruction form was not found...`。

### 17.3 操作数类型

| 类型 | 含义 |
|---|---|
| `gpr` | 通用寄存器（64 位模式 16 个） |
| `imm8` | 8 位立即数 |
| `mem` | 内存操作数 |
| `str` | 栈寄存器（8 个，X87/MMX 遗留指令） |
| `vec` | SIMD 寄存器（SSE/AVX 16 个，AVX-512 32 个） |
| `omr` | op-mask 寄存器（仅 AVX-512） |
| `gpr.a` | 必须固定到寄存器 a |
| `__reg` | 宏参数的寄存器类型 |

### 17.4 固定寄存器 `===`

```jai
#asm {
    t: gpr === a;       // t 固定到 a（rax/eax/ax/al）
    u: gpr === c;       // u 固定到 c（rcx/...）
    v: vec === 9;       // v 固定到 xmm9/ymm9/zmm9
    mov w: gpr === 15, 10;
}

x: u64 = 197589578578;
y: u64 = 895173299817;
z: u64 = ---;
#asm {
    x === a;            // 高层变量直接绑定物理寄存器，不产生 mov
    z === d;
    mul z, x, y;
}
```

- `===` 是**编译期别名绑定**，不是数据搬运。
- 被固定变量的值会被指令副作用改写：上例 `mul` 覆盖了 `x`，`z` 取 `rdx` 的低 64 位。
- 可用寄存器名：`a, b, c, d, sp, bp, si, di`，或 0–15 的整数；按声明类型解释（`gpr === 0` 是 GPR0，`vec === 9` 是 xmm9）。
- 数字与寄存器的对应关系按操作数类型区分，不要跨类型套用。

### 17.5 内存操作数

格式固定为：

```
[base + index * scale + displacement]
```

- base 必填且为 gpr。
- index 可选（gpr；部分指令允许 vec，即 VSIB）。
- scale 只能是 1、2、4、8，省略默认 1。
- displacement 是 8/32 位有符号字节偏移。
- 顺序不能变：`[pointer + i*4]` 合法，`[pointer + 4*i]` 不合法。

```jai
#asm {
    mov a:, [pointer];
    mov a,  [pointer + 8];
    mov a,  [pointer + i*1];
    lea.q rax, [rdx + rax*4];
}
```

- 数组索引要自己乘以元素字节大小（float 乘 4）。
- LEA 中常量必须在变量之后：`[rdx + rax*4]`，不能写 `[rax*4 + rdx]`。

### 17.6 SIMD 与特性标记

```jai
array := float32.[1, 2, 3, 4];
ptr := array.data;
#asm {
    v: vec;
    movups.x v, [ptr];
    addps.x v, v;
    movups.x [ptr], v;
}
// => 2, 4, 6, 8
```

- `.x` = 128 位（4×float32 或 16×u8）；`.y` = 256 位；`.z` = 512 位。
- 特性标记三层叠加：
  1. 构建选项 `machine_options.x86_features.leaves`（全局）；
  2. 块级 `#asm AVX, AVX2 { ... }`；
  3. 运行期检测：

```jai
cpu_info := get_cpu_info();
if check_feature(cpu_info.feature_leaves, x86_Feature_Flag.AVX2) {
    #asm AVX2 { pxor v1:, v1, v1; }
} else {
    print("AVX2 not available\n");
}
```

- 已知特性名：`MMX`、`SSE3`、`AVX`、`AVX2`、`AVX-512`。
- 不写后缀时操作数宽度随特性集变化；**建议永远显式写 `.x/.y/.z`**。

### 17.7 宏与 `__reg`

```jai
add_regs :: (c: __reg, d: __reg) #expand {
    #asm {
        add c, d;
    }
}
```

- 寄存器**不能传给普通过程**，只能传给宏的 `__reg` 参数。
- 传参不产生 `mov`，只是把寄存器名绑定到同一份分配。
- 这正是 `#asm` 需要 `#expand` 的原因。

### 17.8 编译期执行汇编

```jai
do_some_work :: (a: int, b: int) -> int {
    #asm { add a, b; }
    return a;
}
A :: #run do_some_work(10, 13);   // 23
```

- `#asm` 在编译期被编译成机器码，然后由解释器以原生速度执行。

### 17.9 `#bytes`

- book 只有一句定义：把单个字节作为机器码放进程序，可用于自己写汇编器。
- 没有语法示例、长度/对齐/段限制说明；本文标注「未验证」。

### 17.10 使用场景与限制汇总

- 适用：定制 CPU 指令、SIMD 并行、显式控制代码生成、实现原子操作。
- 不适用：普通业务逻辑；跨平台代码。
- 限制：仅 x86-64；无跳转/调用；变量作用域单向；固定寄存器会被副作用改写；特性标记必须配合运行期检测。
- 标准库中的使用：`Basic`（Apollo Time）、`Atomics`（`lock_xchg`）、`Bit_Operations`、`Runtime_Support`。

---

## 18. C/C++ 互操作

### 18.1 `#foreign` 与 `#system_library`

```jai
libc :: #system_library "libc";

rand   :: () -> s64                             #foreign libc;
strlen := (s: string) -> int                    #foreign libc;
printf := (s: string, args: ..[] Any) -> int    #foreign libc;
```

- 签名必须写成 Jai 语法（返回类型放末尾）。
- `#system_library "名字"` 声明操作系统库：Windows 用 `"msvcrt"`、`"kernel32"`、`"user32"`、`"d3d11"`；Linux 用 `"libc"`、`"libm"` 等。
- `#foreign 库标识符` 把符号声明为外部实现。

### 18.2 `#library`（第三方/自带动态库）

```jai
lz4 :: #library "liblz4";

LZ4_compressBound :: (inputSize: s32) -> s32 #foreign lz4;
compress_bound :: (inputSize: s32) -> s32 #foreign lz4 "LZ4_compressBound";
```

- `#foreign lib "CName"` 的第三个位置给出真实链接符号名，从而在 Jai 里用短名。
- 引号内可写相对/绝对路径：`FMOD :: #library "../../lib/fmod";`。
- Windows 需要**导入库 `.lib`**；只有 `.dll` 会报 `LNK1181: cannot open input file 'xxx.lib'`。
- `.dll` / `.so` 必须放在生成的可执行文件旁边（或系统搜索路径）。
- 动态库缺失报：`Dynamic library load failed. Error code 126, message: The specified module could not be found`。

### 18.3 头文件转 Jai 的四步

1. 把 C 声明改成 `名字 :: (参数) -> 返回类型`；
2. 返回类型移到参数表后；
3. 加 `#foreign 库`；
4. **交换参数类型与名字的顺序**（Jai 是 `名字: 类型`）。

细节：

- `char*` → `*u8`；`const char*` 去掉 `const`，用 `*u8`。
- C 引用 `&` → 指针 `*`。
- `int`/`float` 宽度不确定时先按 32 位试。
- 枚举几乎总是显式 32 位（`enum s32` / `enum_flags u32`）。
- 参数名与 Jai 关键字冲突时改名（如 `context` → `ctx`）。
- 跑通后核对回传数据；宽度错会表现为数据错乱而不是编译错误。

### 18.4 `#c_call` 与 `#type`

```jai
IL_LoggingLevel :: u16;
IL_Logger_Callback :: #type (level: IL_LoggingLevel, text: *u8, ctx: *void) -> void #c_call;

logger_callback :: (level: IL_LoggingLevel, text: *u8, ctx: *void) #c_call {
    new_context: Context;
    push_context new_context {
        log("%", to_string(text));
    }
}
```

- `#type (...)` 声明过程类型（对应 C 的 `typedef void (*F)(...)`）；无返回值也要写 `-> void`。
- `#c_call` 让过程使用 C ABI。
- **`#c_call` 过程内不能直接调用 Jai 原生过程**：

```
Error: Cannot call into a native procedure, from a #c_call procedure, without using push_context.
```

- 必须 `push_context <Context 变量> { ... }`。
- 回调传给 C 时，Jai 会生成 C ABI 跳板；Dai 中该跳板名为 `__c_abi` thunk，注册回调时必须用它而不是 Jai 过程本体。
- Windows x64（MSVC C ABI）下，聚合体（`struct`/`union`/静态数组）的传参规则：
  - 大小为 1/2/4/8 字节：按同宽整数（`i8/i16/i32/i64`）走整数寄存器，不按结构体逐字段展开。
  - 大小 > 8 字节：传「指向调用方副本的指针」（LLVM 的 `byval`，对齐 8）。
  - 返回值 > 8 字节：改用隐藏的 sret 指针。
  - 这些规则对 `#foreign` 声明与 `#c_call` 过程一致；写错会表现为参数整体错位或回调地址非法，而不是编译错误。

### 18.5 字符串 ABI 的坑

```jai
str := "Hello";
print("%\n", strlen(str));   // 1，不是 5
```

- Jai 的 `string` 是 `{count, data}`，C 只收到 `data` 指针且期望零结尾。
- 跨语言传字符串要显式 `to_c_string(str)`（堆分配，需 `free`），或传 `*u8 + 长度`。
- 从 C 收到的 `*u8` 用 `to_string(p)` 转回 Jai 字符串（零结尾）。

### 18.6 C++ 方法 `#cpp_method`

```jai
normal_method :: (this: *VirtualCppSub) -> void
    #cpp_method #foreign cpp_library "?normal_method@VirtualCppSub@@QEAAXXZ";
```

- `#cpp_method` 表示 `this` 是第一个参数，使用 C++ 成员函数调用约定。
- 符号名是 MSVC 修饰名（mangled name）。
- `Bindings_Generator` 可以从 C/C++ 头文件批量生成这类绑定。
- 生成文件会被下次生成覆盖，手改前先备份。

### 18.7 平台分派

```jai
#if OS == .WINDOWS {
    kernel32 :: #system_library "kernel32";
    GetComputerNameA :: (lpBuffer: *u8, nSize: *u32) -> s32 #foreign kernel32;
} else #if OS == .LINUX {
    libc :: #system_library "libc";
    gethostname :: (name: *s8, namelen: size_t) -> s32 #foreign libc;
}
```

- `#if` 只编译命中分支；非目标平台的头文件不会被解析。
- `OS`、`CPU` 是 Preload 常量。
- 官方 Jai 的 Windows 工具链需要 Windows SDK 与 VC++ 工具链。Dai 已把链接期库随编译器分发（仓库根目录 `libs/win64`，含 CRT 归档与系统导入库），因此**编译/链接不再需要安装 Visual Studio 或 Windows SDK**；但产出的 exe 默认使用动态 CRT，运行机仍需 VC++ Redistributable（`VCRUNTIME140.dll`、`MSVCP140.dll`）。Linux 常见 32/64 位库混装错误（`wrong ELF class`）。

### 18.8 回调、上下文与线程

- C 回调可能从任意线程进入，不能假设 Jai 的 `context` 可用。
- 回调内要么 `push_context`，要么只用 `#no_context` 的底层函数。
- 回调用到的 Jai 过程必须 `#c_call`，否则 ABI 不匹配，C 侧调用会崩溃。

---

## 19. 集成构建系统

### 19.1 Workspace 模型

`Workspace :: s64`。启动时：

| Workspace | 内容 |
|---|---|
| 1 | `Default_Metaprogram`（`modules/Default_Metaprogram.jai`） |
| 2 | 命令行指定的目标程序（`main.jai`） |
| 3+ | 构建脚本用 `compiler_create_workspace()` 创建 |

```jai
w2 := get_current_workspace();          // 运行期返回 0
w3 := compiler_create_workspace();
if !w3 { print("Workspace creation failed.\n"); return; }
ws4 := compiler_create_workspace("Workspace 4");
```

- `compiler_create_workspace` **只能在编译期调用**。
- 工作区之间完全隔离，可分别产出 exe / 静态库 / 动态库。
- 每个工作区有独立的 `Build_Options`。

### 19.2 最小构建脚本

```jai
build :: () {
    w := compiler_create_workspace();
    if !w { print("Workspace creation failed.\n"); return; }

    target_options := get_build_options(w);
    target_options.output_executable_name = "program";
    set_build_options(target_options, w);

    add_build_file(tprint("%/main.jai", #filepath), w);
    set_build_options_dc(.{do_output=false});
}

main :: () {}
#run build();
```

固定四步：

1. `compiler_create_workspace()` 建工作区；
2. `get_build_options(w)` 取选项；
3. 改字段；
4. `set_build_options(options, w)` 回写；
5. `add_build_file` / `add_build_string` 加入源。

- `#load` 引入的文件会被自动编译，不必逐个添加。
- `set_build_options_dc(.{do_output=false})` 关闭构建脚本自身的产物（`_dc` = During Compile）。
- 再加 `write_added_strings=false` 可关掉 `.build` 中的生成字符串和统计。
- 构建脚本必须有 `main`（可以为空），否则报 `No entry point`。

### 19.3 用字符串构建

```jai
add_build_string(TARGET_PROGRAM_TEXT, w);
```

- 第二个参数是目标工作区；`-1` 表示当前工作区。
- 常与 `#placeholder` 配合：先占位，再注入定义。

### 19.4 `Build_Options` 主要字段

```jai
target_options.backend = .LLVM;                     // 或 .X64
set_optimization(*target_options, Optimization_Type.DEBUG, true);

target_options.output_type = .EXECUTABLE;
// .NO_OUTPUT / .EXECUTABLE / .DYNAMIC_LIBRARY / .STATIC_LIBRARY / .OBJECT_FILE

target_options.output_executable_name = "my_program";  // 仅文件名，不含扩展名
target_options.output_path = "./.build";
target_options.intermediate_path = #filepath;
target_options.import_path = import_path;              // [..]string

target_options.stack_trace = false;
target_options.backtrace_on_crash = .OFF;
target_options.array_bounds_check = .ON;               // .OFF / .ON / .ALWAYS
target_options.cast_bounds_check  = .FATAL;
target_options.null_pointer_check = .ON;
target_options.relative_pointer_bounds_check = .ON;

target_options.enable_bytecode_inliner = true;
target_options.runtime_storageless_type_info = true;
target_options.dead_code_elimination = .NONE;
target_options.text_output_flags = 0;
target_options.emit_debug_info = .NONE;
target_options.llvm_options.code_gen_optimization_level = 2;
target_options.llvm_options.output_bitcode = true;
```

`Optimization_Type`：

```
DEBUG = 0, VERY_DEBUG = 1, OPTIMIZED = 2, VERY_OPTIMIZED = 3,
OPTIMIZED_SMALL = 4, OPTIMIZED_VERY_SMALL = 5
```

- 优化构建编译时间约 10×，运行约 2× 于未优化，并自动关闭运行时检查。
- 通常只需 `set_optimization`；逐个设检查项属于演示用途。
- 约 45 个字段，另有 `compile_time_command_line`、`llvm_options`、`x64_options` 子结构。

### 19.5 编译器消息循环

```jai
compiler_begin_intercept(w);
add_build_file(tprint("%/main.jai", #filepath), w);
message_loop();
compiler_end_intercept(w);
```

```jai
message_loop :: () {
    while true {
        message := compiler_wait_for_message();
        if !message break;

        if message.kind == {
            case .COMPLETE; break;
            case .FILE;        { mf := cast(*Message_File) message; }
            case .IMPORT;      { mi := cast(*Message_Import) message; }
            case .PHASE;       { mp := cast(*Message_Phase) message; }
            case .TYPECHECKED; { mt := cast(*Message_Typechecked) message; }
            case .DEBUG_DUMP;  { md := cast(*Message_Debug_Dump) message; }
            case .ERROR;       { /* 处理错误 */ }
            case;
                compiler_report(tprint("Unhandled message type %!\n", message.kind));
        }
    }
}
```

消息类型：

| 类型 | 触发 |
|---|---|
| `IMPORT` | 每个模块一次 |
| `FILE` | 每个源文件一次 |
| `PHASE` | 编译阶段变化 |
| `TYPECHECKED` | 类型检查完成 |
| `DEBUG_DUMP` | 编译期崩溃转储 |
| `ERROR` | 编译错误 |
| `COMPLETE` | 构建完成，带 `error_code` |

阶段枚举：

```jai
phase: enum u32 {
    ALL_SOURCE_CODE_PARSED        :: 0;
    TYPECHECKED_ALL_WE_CAN        :: 1;
    ALL_TARGET_CODE_BUILT         :: 2;
    PRE_WRITE_EXECUTABLE          :: 3;
    POST_WRITE_EXECUTABLE         :: 4;
    READY_FOR_CUSTOM_LINK_COMMAND :: 5;
}
```

典型用法：

- 只做类型检查：收到 `TYPECHECKED_ALL_WE_CAN` 后 `exit(0)`。
- 生成代码：该阶段之后 `add_build_string(code, w)`（用布尔量保证只执行一次）。
- 自定义输出：放在 `PRE_WRITE_EXECUTABLE`，避免与编译器诊断交错。

### 19.6 构建后运行

```jai
message_complete := cast(*Message_Complete) message;
success := message_complete.error_code == 0;
if success { run_command(target_options.output_executable_name); }
```

- `run_command` 来自 `Process` 模块。
- 元程序参数来自 `target_options.compile_time_command_line`，实测格式：

```
["30.14_build_inlining.jai", "-", "main8"]
```

即 `args[0]` 是脚本名，`args[1]` 是分隔符，`args[2]` 起才是用户参数。

### 19.7 产出动态库与 `#program_export`

```jai
options.output_type = .DYNAMIC_LIBRARY;
options.output_executable_name = "dynlib";
set_build_options(options, w);

compiler_begin_intercept(w);
add_build_file("dynlib.jai", w);
while true {
    message := compiler_wait_for_message();
    if !message break;
    if message.kind == .COMPLETE {
        mc := cast(*Message_Complete) message;
        if mc.error_code != .NONE { print("DLL failed\n"); return; }
        break;
    }
}
```

被导出侧：

```jai
#program_export
dll_func :: () #no_context {
    write_string("Hello Sailor!\n");
}
```

调用侧：

```jai
dynlib :: #library,no_static_library "dynlib";
dll_func :: () #no_context #elsewhere dynlib;
```

- `#program_export` 标记导出符号；`#no_context` 导出函数首选。
- `#library,no_static_library` 表示只有动态库，没有静态库可链。
- `#elsewhere` 声明实现在别处（另一个工作区产物）。
- **构建 DLL 的工作区必须跑完消息循环**，否则 DLL 可能未落盘。

### 19.8 把二进制烘进可执行文件

```jai
data1 :: #run add_global_data(
    xx join("GIF89a\x01\x00..."),
    .READ_ONLY,
);
data2 :: #run add_global_data(xx read_entire_file("pixel.png"), .READ_ONLY);
```

- `add_global_data(bytes, .READ_ONLY)` 在编译期把数据写入可执行文件的数据段。
- 用于单文件分发、启动即读。

---

## 20. 线程与进程

### 20.1 线程基础

```jai
thread_proc :: (thread: *Thread) -> s64 { return 0; }

thread1 := New(Thread);
thread_init(thread1, thread_proc);
defer { thread_deinit(thread1); free(thread1); }

thread_start(thread1);
sleep_milliseconds(1000);
while !thread_is_done(thread1) { }
```

- 线程入口签名固定为 `(thread: *Thread) -> s64`。
- `thread_init` 只初始化，不启动；`thread_start` 才运行。
- 主线程必须先等待/睡眠，否则 main 退出会截断子线程。
- 每个线程有独立 `Context` 与临时存储，因此 temp 天然线程隔离、无需加锁。

### 20.2 `Thread_Group`（work-stealing 线程池）

```jai
Thread_Group_Proc :: #type (group: *Thread_Group, thread: *Thread, work: *void)
                        -> Thread_Continue_Status;

thread_group: Thread_Group;
init(*thread_group, 4, thread_test, true);   // 4 个线程，启用 work stealing
thread_group.logging = false;
start(*thread_group);

for i: 0..10 add_work(*thread_group, null);
sleep_milliseconds(5000);
shutdown(*thread_group);
```

- 回调返回 `.CONTINUE` 继续、`.STOP` 结束该线程。
- 一个 group 只执行一个过程，变化的是 `work` 指针。
- `get_completed_work(*group)` 取得已完成 work 列表。
- 线程调度顺序完全随机；不要依赖输出顺序。
- `shutdown` 前不能退出 main。

线程数建议：

```jai
num_cpus := get_number_of_processors();
if num_cpus > 200 num_cpus = 200;
#if (OS == .WINDOWS) || (OS == .LINUX) { num_cpus /= 2; }
num_threads := max(num_cpus - 1, 2);
```

### 20.3 Mutex

```jai
mutex1: Mutex;
init(*mutex1, "Critical");
{
    lock(*mutex1);
    defer unlock(*mutex1);
    print("critical section\n");
}
```

- `init(*mutex, 名字, 锁序 := -1)`；未给锁序为 -1，不参与检查。
- `#import "Thread"()(DEBUG=true)` 会检查锁序严格递减；乱序报：

```
Attempt to lock mutexes out of order.
Lock order must strictly decrease, so this is invalid.
```

- book 明确标注：**DEBUG 参数自 beta 0.1.055b 起被临时禁用**，顺序检查目前不生效。
- 解锁用 `defer`，避免提前 return 漏解锁。

### 20.4 进程（`Process` 模块）

```jai
run_command :: (
    args: .. string,
    working_directory := "",
    capture_and_return_output := false,
    print_captured_output := false,
    timeout_ms := -1,
    arg_quoting := Process_Argument_Quoting.QUOTE_IF_NEEDED,
) -> (process_result: Process_Result,
      output_string := "",
      error_string := "",
      timeout_reached := false);
```

```jai
create_process :: (
    process: *Process,
    args: .. string,
    working_directory := "",
    capture_and_return_output := false,
    arg_quoting := Process_Argument_Quoting.QUOTE_IF_NEEDED,
    kill_process_if_parent_exits := true,
) -> success: bool;

write_to_process :: (process: *Process, data: [] u8)
                    -> success: bool, bytes_written: int;

read_from_process :: (process: *Process, output_buffer: [] u8,
                      error_buffer: [] u8, timeout_ms := -1)
                     -> success: bool, output_bytes: int, error_bytes: int;
```

- `run_command` 除第一个 `..string` 外全部有默认值，返回值可以整体忽略。
- `create_process` 返回 bool；`kill_process_if_parent_exits` 默认 true。
- `write_to_process` 写 stdin；`read_from_process` 同时分离 stdout/stderr。
- 构建脚本里执行编译器、运行生成的 exe 都靠它。

### 20.5 线程/进程的常见坑

- 不要在未 `thread_start` 前假设线程已运行。
- 不要在线程池未 `shutdown` 时退出。
- 线程内创建的资源（Context、temp）不跨线程复用。
- 多线程共享数据需要自己加锁；Jai 不提供数据竞争检查。
- `run_command` 的输出捕获要显式开启，否则读不到。

---

## 21. 调试、断言与测试

### 21.1 运行期断言

```jai
assert(condition);
assert(condition, "message %\n", value);
```

- 失败时打印 `Assertion failed:`、消息与栈回溯，并触发断点。
- 发布版可用 `#import "Basic"()(ENABLE_ASSERT=false);` 彻底剔除。
- `assert` 是 Basic 模块过程，不是语言指令。

### 21.2 编译期断言

```jai
#assert condition "message";
#assert((M & (M - 1)) == 0);
```

- 失败报 `Error: Compile-time assertion failed. "..."`，停止编译。
- 可与运行期断言按常量性组合：

```jai
#if is_constant(y) {
    #assert(y != 0);
} else {
    assert(y != 0);
}
```

### 21.3 崩溃与栈回溯

- 运行期崩溃输出：

```
The program crashed. Printing the stack trace:
handle_exception   c:\jai\modules\Runtime_Support_Crash_Handler.jai:211
main               d:\...\20.1_crash.jai:5
```

- 由 `Runtime_Support_Crash_Handler.jai` 提供；`-no_backtrace_on_crash` 可关闭（Windows 上可能静默退出）。
- 常量除零在编译期就报 `Error: Division by zero.`。
- 调试技巧：在 `main` 第一行加 `defer print("ended gracefully\n");`，没看到就是静默崩溃。
- 打印指针内容：`print("%\n", <<ptr);`。

### 21.4 编译期调试

```jai
#run print("value: %, type: %\n", var1, type_of(var1));
#run main();       // 把整个程序放到编译期跑，便于用 -debugger
```

- `jai -debugger file.jai` 在编译期执行崩溃时进入字节码调试器。
- 调试器命令：`c/cont`、`n/next`、`q/quit`、`r/return`、`v(编号)`、`w/where`、`?/help`。
- `#dump` 打印过程字节码：

```jai
add :: (n: int, m: int) -> int #dump { return n + m; }
```

```
0| binop v4, v1 + v2
1| return_value v4 -> 1
2| return
```

- `-debug_for` 允许单步进入 `for_expansion` 宏。

### 21.5 外部调试器

```jai
Debug :: #import "Debug";
#import "Basic";

main :: () {
    Debug.init();
    Debug.attach_to_debugger();
    Debug.breakpoint();
    // ...
}
```

- `Debug.init()` 安装崩溃处理器；`attach_to_debugger()`/`breakpoint()` 可在指定位置触发。
- `-natvis` 配合 `jai.natvis` / `jai.natstepfilter` 改善 Visual Studio 显示。

### 21.6 测试

- 标准库**没有内置 Test 模块**（book 明确说明）。
- 可用手段：
  1. 运行期 `assert`；
  2. 编译期 `#assert`；
  3. 自建框架：给测试过程加 `@Test` note，构建期用元程序在 `TYPECHECKED` 消息中收集所有带 note 的过程，再生成调用它们的构建字符串；
  4. 第三方 `Stubborn`。
- `@Test` 只是约定式 note，不是语言关键字。
- 测试框架的可行基础：编译器消息循环 + `type_info`/AST 操作。

### 21.7 其他调试指令

| 指令 | 用途 |
|---|---|
| `#dump` | 打印过程字节码 |
| `#deprecated "msg"` | 调用点警告 |
| `#assert` | 编译期断言 |
| `#location(code)` | 定位 Code |
| `#caller_location` | 调用点位置 |
| `#procedure_name()` | 过程名 |

---

## 22. 标准库模块速览

> 以下只列与语言使用密切相关的模块与要点；完整 API 以模块源码为准。

| 模块 | 作用 | 语言相关要点 |
|---|---|---|
| `Preload` | 编译器隐式加载的最小定义 | `Context`、`Allocator`、`Type_Info`、`For_Flags`、`memcpy` 等 intrinsic |
| `Basic` | 常用运行时设施 | `print`、`sprint`、`tprint`、`assert`、`exit`、`New`、`array_add`、时间、随机、命令行参数 |
| `String` | 字符串处理 | `to_string`、`copy_string`、`join`、`split`、`trim`、`to_c_string`、`String_Builder` |
| `Math` | 数学 | `Vector2/3/4`、`Matrix4`、`sin/cos`、`PI`；大量运算符重载 |
| `Random` | 随机数 | `random_seed`、`random_get`、`random_*`，状态存于 `context.random_state` |
| `Sort` | 排序 | 泛型排序过程，依赖比较过程 |
| `Hash_Table` | 哈希表 | 多态结构体 `Table(K, V)`、`table_find` 多返回值 |
| `Pool` / `Flat_Pool` | 对象池 | 分配器实现，配合 `push_allocator` |
| `File` | 文件读写 | `file_open`、`file_read`、`file_write`、`read_entire_file`、`write_entire_file` |
| `File_Utilities` | 目录遍历 | `visit_files` 回调，`using info` 提升字段 |
| `File_Async` | 异步文件 | 线程 + 回调 |
| `File_Watcher` | 文件变更监听 | 平台相关 |
| `Process` | 进程 | `run_command`、`create_process`、管道读写 |
| `Thread` | 线程 | `Thread`、`Thread_Group`、`Mutex`、`thread_*` |
| `System` | 系统信息 | `get_number_of_processors`、`get_path_of_running_executable` |
| `Compiler` | 编译期 API | workspace、build options、消息循环、AST、类型表 |
| `Program_Print` | AST 打印 | `print_expression`、`print_type_to_builder` |
| `Machine_X64` | CPU 特性 | `get_cpu_info`、`check_feature`、`enable_feature` |
| `Bindings_Generator` | C/C++ 绑定生成 | 从头文件生成 `#foreign` / `#cpp_method` 声明 |
| `Check` | 编译器插件 | 检查 `print` 参数数量 |
| `Debug` | 调试 | `init`、`attach_to_debugger`、`breakpoint` |
| `GL` | OpenGL | 动态加载 `wglGetProcAddress` / `dlsym` |
| `Window_Creation` / `Input` | 窗口与输入 | 平台封装 |
| `Simp` / `GetRect` | 2D 渲染 / 立即模式 UI | 依赖 GL；`#expand` 宏较多 |
| `SDL` / `glfw` / `Raylib` | 第三方窗口/图形 | 需要把动态库放到 exe 旁 |
| `Curl` | HTTP | 动态库依赖 |
| `Atomics` | 原子操作 | 内联汇编实现 `lock_xchg` 等 |
| `Bit_Operations` | 位操作 | 内联汇编/内建 |

### 22.1 常用内建/预加载过程

| 名字 | 说明 |
|---|---|
| `print` | 格式化输出到 stdout |
| `sprint` | 格式化到堆字符串（需 `free`） |
| `tprint` | 格式化到临时存储 |
| `print_to_builder` | 格式化到 `String_Builder` |
| `type_of(x)` | 取得表达式类型（`Type`） |
| `type_info(T)` | 取得 `*Type_Info_*` |
| `size_of(T)` | 类型大小（字节） |
| `is_constant(x)` | 是否编译期常量 |
| `alloc` / `free` | 原始内存 |
| `New` / `NewArray` | 类型化分配 |
| `array_add` / `array_free` | 动态数组 |
| `memcpy` / `memset` / `memcmp` | 内存操作（intrinsic） |
| `assert` | 运行期断言 |
| `exit(code)` | 退出进程 |
| `get_command_line_arguments` | `[]string`，索引 0 是 exe 名 |

---

## 23. book 与 Wiki 冲突及书中疑误

### 23.1 判定原则

1. Wiki 是社区维护的当前语义说明，**优先于 book**。
2. book 是教程，示例跨多个 Jai 版本，存在过时写法与排版错误。
3. 两者都没有明确说明的，标注「未验证」，不写进语法结论。

### 23.2 Wiki 优先的修正项

| 主题 | book 的写法/说法 | Wiki 的写法/说法（采用） |
|---|---|---|
| 运算符重载清单 | 24A 正文只列 `+ - * / += -= *= == != << >> & \| [] % ^ <<< >>>`，但示例使用了 `[]=`、`*[]`、`*=` | Wiki Advanced 明确列出 `[]=` 等索引/复合运算符；**以 Wiki 为准，清单是不完整枚举** |
| `#as` 与 `using` 的顺序 | 12A 用 `#as using pe: Person;`，23B 用 `using #as base: Document;` | Wiki Advanced 统一使用 `using #as 名字: 类型;`；**推荐 `using #as`**，`#as using` 在 book 中也被接受 |
| 多态结构体参数写法 | 23A 同时出现 `struct($T: Type, $N: s64)` 与 `struct(M: int, N: int)` | Wiki 使用带 `$` 的写法；**文档统一写成 `struct($T: Type, $N: int)`**，不带 `$` 的写法未被 Wiki 正式说明 |
| 数组字面量 | 部分旧章节可能使用 `{:Type: ...}` 复合字面量 | Wiki 全面使用 `Type.[...]` / `Type.{...}`；**以 `.[...]` / `.{}` 为准** |
| `#assert` 的消息 | 20A 写成 `#assert condition message` | 51A 使用无消息形式；Wiki 未强制消息；**消息可省略** |
| 反向 `for` 的区间 | 15A 写 `for < i: 5..0`，并要求「range 写成 end..start」 | Wiki Getting Started 明确写 `for < i: 0..5` 输出 5 4 3 2 1 0；**按 Wiki 采用 `0..5`** |

### 23.3 book 内部矛盾与疑误

| 位置 | 问题 |
|---|---|
| 26A §26.1 | 正文说类型表有 355 项，输出索引却出现 381–385 |
| 26A §26.2 | 常量名是 `PIA`，打印却用 `PI` |
| 26A §26.4.5 | 正文引用不存在的 line (0)，变量 `c` 也未定义 |
| 26B §26.5 | `defer` 示例标号 (6A)/(6B)/(6C) 与正文引用错位 |
| 26B / 26C | 两章各自都有 §26.10，主题不同（`#modify` 与 SOA） |
| 26B §26.6 | 正文说用 `i`/`iter` 作为循环变量，实际暴露给调用者的是 `it`/`it_index` |
| 26B §26.7 | 正文引用 line (9)，示例中没有该标号 |
| 26B §26.10 | `proc :: (dest: *$T, value: T)` 示例体内写成 `dest := value;`，按类型应为 `*dest = value;` |
| 26C §26.12 | 示例写成 `# import`（`#` 与 `import` 之间有空格），不符合词法 |
| 26C §26.13 | 正文说 `#type` 定义过程，实际上定义的是过程**类型** |
| 22A §22.2 | 正文说 `my_swap(*a, *b)` 时 `T == *int`，按签名 `*$T` 应为 `T == int` |
| 22A §22.2 | `swap` 的调用示例写成 `n2, m2 = swap(n2, m2);`，与定义（无返回值）不符 |
| 22A §22.7 | 正文称 `map` 返回静态数组，代码实际返回手工分配的 `[]R` |
| 23A §23.5 | `$T/Base` 一段同时说「必须匹配 PolyStruct」和「不必是 PolyStruct」，表述矛盾 |
| 24A §24.1 | 运算符清单漏掉 `[]=`、`*[]`，与本节示例不一致 |
| 21A §21.4 | 标题说「在栈上使用临时存储」，正文只讲 `auto_release_temp`，没有栈分配示例 |
| 27A §27.3 | 示例路径用 `D:\\Jai\\testing`，与 30A「路径永远用 `/`」冲突 |
| 27A §27.3 | `file_read` 声明为双返回值，示例只接收一个 |
| 30A §30.8 | 元程序参数分隔符在 `-` 与 `--` 之间反复，未澄清差异 |
| 30A §30.7/30.14 | `error_code` 一处与 `0` 比较，一处与 `.NONE` 比较 |
| 32A | `create_process` 签名要求 `args: ..string`，示例只传一个参数 |
| 31A | 把线程称为 process，与第 32 章的 OS 进程术语冲突 |
| 02A | 写作 "still closed beta (Jan 2029)"，与 00A/01B 的 2026/2025 冲突 |
| 06B | 写 "10e15 femtoseconds in one second"，应为 `1e15` |
| 19D | 文件内标题写成 "19C_Comparing field names of structs.md" |
| 02B | 选项表把 `-no_inline` 写成 `no_inline`（缺连字符） |
| 04E | `__jai_runtime_init` 返回值被丢弃，注释与实现不完全吻合 |
| 28A | 寄存器数字语义在 GPR 与 SIMD 之间未统一解释；建议按操作数类型理解 |
| 28A | 内存 scale 取值正文说「8、4、2」，列表又说「1、2、4、8」；以列表为准 |
| 28A | AVX 块默认宽度说成 `.y`，但示例用 `.x`；建议总是显式写后缀 |
| 18A | 静态数组字面量在只读段，book 未足够强调写入会崩溃 |

### 23.4 资料未覆盖 / 未验证

以下条目在 book 与 Wiki 中都没有足够明确的语法或语义说明，本文不做结论：

- `#exists`
- `#bytes` 的完整语法与限制
- `if` 的初始化语句形式（`if x := f() { }`）
- 块注释是否可嵌套
- `#no_reset` 是否可用于局部变量（book 只演示全局）
- `auto_release_temp` 的完整调用形式与嵌套行为
- `#import,string` 的完整语义（book 只有零星示例）
- `#module_parameters` 是否允许无默认值的必填参数
- `#scope_*` 的精确生命周期（是否只影响后续声明）
- `#asm` 与 `#bytes` 混用的规则

---

## 24. 与 Dai 编译器的对照（2026-11-21 实测快照）

> 本节是 2026-11-21 用当前 `build/dai.exe` 实测的结果，不再是交接文档的转述。语言语义以第 1–23 章为准，这里只记录 Dai 的已知差异与实现注意点。

### 24.1 Dai 已确认对齐的语义

- `---` 未初始化字面量。
- `#import` 作为表达式（`Math :: #import "Math";`）。
- 调用时跳过带默认值的参数。
- 多返回值整体丢弃。
- `#run` 生成常量。
- `enum_flags` 位运算。
- `#module_parameters` 的 `(name := ...)` 形式。
- 跨模块同名声明报错（带两处位置）。
- 顶层 `#if` 多轮求解。
- `#load` 延迟解析（只在选中的 `#if` 分支加载）。
- `#load` 文件内的过程别名 / `#run` 常量延迟解析。
- `.jai` 与 `.dai` 作为模块文件地位相等。
- `intermediate_path` 默认 `.build`。
- `#string` 结束标记支持逗号。
- `#foreign_library` 名称解析与链接。
- 过程调用 ABI：单返回值直接在寄存器返回，仅多返回值追加隐藏出参。
- `Any.type` 作为 `*Type_Info` 指针（`type_of(a.type) == *Type_Info`）。
- 结构体字段/`New(T)`/结构体数组的默认值。
- 矩阵列向量约定。
- 运行时动态格式字符串装箱分派。
- 跨模块重名检查（struct/enum/全局/常量/类型别名 + 同签名过程）。
- 带显式类型的常量：`X: u32 : 0x100;`。
- `enum u8 #specified { ... }` 及其显式值检查。
- 具体类型的数组字面量：`int.[1, 2, 3]`；`Type.[...]` 仍不支持（见 24.2）。
- 匿名 `push_context { ... }`：压入当前上下文副本，块内修改生效、块尾恢复。
- `push_context, defer_pop;` 与 `context = saved_context;`：`#c_call` 回调恢复 Jai 侧上下文的常用写法。
- `#c_call` / `#foreign` 的 Win64 C ABI：1/2/4/8 字节聚合体按整数寄存器传递，>8 字节参数按 `byval`，>8 字节返回值用隐藏 sret 指针。
- 结构体布局：数组字段的元素结构体在父结构体布局前解析。例如 `instances: [6] Vector4` 必须贡献 96 字节（`Cull_Job` 曾因此算成 48 而非 144 字节）。
- `log` / `log_error` 首参为 `string` 时解析到 Basic 的 `dispatch_log`（最终送到 `context.logger`），不再走编译器内置直写。
- 入口实现：`Runtime_Support.runtime_entry` 导出为 C `main`，`program_entry` 负责全局初始化并调用用户 `main`；Dai 不生成 `push_context first_thread_context`，而是使用全局 `context`（见 24.2）。

### 24.2 Dai 已知未支持

| 特性 | 说明 |
|---|---|
| `Type.[...]` 推断数组 | 以 `Type` 值（变量/参数/名为 `Type` 的前缀）为前缀的数组字面量；`int.[...]` 可用 |
| `if x := f() {}` | `if` 初始化语句（Jai 资料未明确，需先验证 Jai 本身） |
| `**$T/xxx` | 多态指针的深层约束写法 |
| `{:Type: ...}` | 旧式复合字面量（Jai 现代写法是 `.[...]` / `.{}`） |
| `type_info(*T)` | 指针类型作为 `type_info` 参数时报 `type_info expects a type name` |
| 无返回类型过程中的 `#if is_constant($$参数)` | 报 `the '#if' condition must be a constant`；同一过程写成 `-> int` 等带返回类型时正常（`pass/1.1.4.jai` 可作回归用例） |
| 每线程独立的 `context` | Dai 用一个全局 `context` 变量模拟，线程间共享；Jai 语义是每线程一份，跨线程回调需自行保存/恢复 |

### 24.3 `context` 的初始化（2026-11-21 已修复）

两条启动路径现在都会得到完整的 `Context` 默认值：

- **默认（`dai file.jai`）**：生成独立可执行文件（Windows 为 `.exe`，Linux/macOS 无扩展名），入口走 `Runtime_Support.runtime_entry`，由它调用 `__jai_runtime_init` 并安装上下文；`program_entry` 只补写运行时 allocator 指针。
- **`dai -interp file.jai`**：JIT 解释运行，不经过 `runtime_entry`，由 `program_entry` 先对 `context` 全局应用结构体默认值（`logger`、`assertion_failed`、`allocator` 等），再补写运行时 allocator。遇到 `#library,no_dll` 时仍会临时链接一个可执行文件再运行。

因此现在可以直接 `log(...)` / `log_error(...)`、用 `assert`，不需要手动设置 `context.logger` 或 `context.assertion_failed`。`tprint` 仍走全局 `temp`。`log_error` 经默认 logger 的 `to_standard_error` 路由到 stderr；`write_strings(..., to_standard_error = ...)` 会逐个字符串调用 `write_string`，因此选流和输出锁都与模块实现一致。

### 24.4 对实现者的提示

- 先核实 Jai 本身是否有该特性，再判断 Dai 是「缺失」还是「不需要支持」。
- 仍必须保留的编译器内建：`print` / `tprint` / `sprint` / `log` 的编译期格式化、`assert` 的惰性消息、`New` / `NewArray`、`memcpy` / `memset`、`bake` / `offset_of` / `type_info` 等反射。
  - `type_to_string` / `get_field` / `is_subclass_of` / `enum_highest_value` 优先走模块实现：程序里能解析到同名过程时，编译器内建不再拦截。运行时 `Type_Info` 描述符已按 prelude 的 `Type_Info_*` 布局生成（struct 的 `name`/`members`、enum 的 `name`/`names`/`values`、array 的 `element_type`/`array_type`/`array_count`、pointer 的 `pointer_to`、integer 的 `signed`、proc 的 `argument_types` 等；member 的 `flags` 用 prelude 的 `USING=0x4` / `AS=0x10`），所以模块版可以直接读取这些字段。`type_to_string(null)` 没有可查描述符，仍由内建的折叠分支返回 `"unknown"`。
  - 模块的 `New` 只有 `(T, initialized)` 两个参数，而 `New(T,, allocator)` 依赖编译器内的 allocator 覆写路径，所以 `New` / `NewArray` 仍由内建处理。
  - `enum_highest_value` 的模块实现建立在 `enum_range` 内建之上；`enum_range` 是模块需要的那个内建，必须保留。
- CLI：`dai <file>` 默认生成可执行文件（输出在源文件旁）；`-exe <name>` 指定输出的可执行文件名或路径（可含目录与扩展名，如 `-exe build/app.exe`；裸名字输出到当前目录；没有扩展名时自动补上平台后缀 `.exe`）；`-interp` 走 JIT 直接运行；`-check` 只做语义检查；`-emit-ir` 打印 LLVM IR；`-I <dir>` 增加模块搜索目录。
- 用最小探针（`_*.jai`，放临时目录或根目录，用完删除）验证，不要只读文档。
- 修改编译器时不要引入新警告（`build.bat` 使用 `/W3`）；`src/` 内注释只用 ASCII。
- 回归基线：`pass/` 全部用例、`examples/**/main.jai -check`、`examples/game3d/game/main.exe --smoke`。
- 新特性优先做「加法」，不要改变已确认语义。
- 链接工具链：`build/lld-link.exe` 与仓库根 `libs/win64` 随仓库分发。`dai.exe` 查找 `lld-link` 的顺序是 `exeDir/lld-link.exe` → `DAI_LLD_PATH` → 系统 `PATH`；库目录顺序是 `exeDir/libs/win64` → `exeDir.parent/libs/win64` → 已安装的 VS/SDK。
- 默认链接 `runtime_md.obj`（动态 CRT），产物依赖 `VCRUNTIME140.dll` / `MSVCP140.dll`；若改为 `/MT` 的 `runtime.obj`，需先处理与 SDL2、wgpu 等静态库混链时的重复 CRT 符号。
- 调试链接命令行：设置 `DAI_DEBUG_LINK=1`，编译器会把真实 `lld-link` 命令行打印到 stderr。

---

## 附录 A. 语法速查表

### A.1 声明

```jai
CONST :: value;                  // 编译期常量
CONST2 : Type : value;           // 带类型常量
var : Type = value;              // 变量
var2 : Type;                     // 零值
var3 := value;                   // 推断变量
var4 : Type = ---;               // 不初始化

Proc :: (a: Type, b := default) -> R, R2 { ... }
Proc2 :: (a: Type) => expr;
Generic :: (x: $T) -> T { ... }
Generic2 :: ($T: Type, x: T) -> T { ... }

S :: struct { field: Type = default; }
U :: union { a: A; b: B; }
E :: enum { A; B :: 5; C; }
F :: enum_flags u32 { A; B; C; }
O :: struct { using base: Base; }
```

### A.2 类型

```jai
bool
s8 s16 s32 s64 s128
u8 u16 u32 u64 u128
int            // s64
float          // float32
float32 float64
string
void
Any
Type
Code
*T  **T  *void
[N]T  []T  [..]T
(T1, T2) -> R
#type (T1) -> R
#type,distinct T
#type,isa T
```

### A.3 控制流

```jai
if cond { } else if cond2 { } else { }
if cond then stmt;
if v == { case 1; ... case; ... }
if #complete e == { case E.A; ... }
while cond { }
while name := cond { break name; }
for 0..n { }
for < i: 0..n { }        // 反向遍历（Wiki 写法）
for arr { ... it ... it_index ... }
for v, i: arr { ... }
for *elem: arr { ... }
for :macro_name container { ... }
break; continue; break label; continue label;
remove it;
defer statement;
return; return a; return a, b;
```

### A.4 类型转换

```jai
cast(T) x
cast,no_check(T) x
cast,trunc(T) x
xx x
ifx cond then a else b
#ifx cond then a else b
```

### A.5 元编程

```jai
#run expr;
#run { ... }
#if const_expr { } else { }
#insert "code";
#insert #run gen();
#insert -> string { ... }
#insert,scope() code;
#code { ... }
f :: () #expand { ... }
#modify { return true; }
#bake_arguments f(a = 1)
#bake_constants f(T = int)
#assert cond "msg";
#placeholder NAME;
#type (int) -> int
#caller_location
#caller_code
#file #line #filepath #location(code)
#procedure_name()
#this
```

### A.6 导入/构建/外部

```jai
#import "Mod";
Mod :: #import "Mod";
#import, file "a.jai";
#import, dir "dir";
#import, string "code";
#load "a.jai";
#module_parameters (X := 1);
#module_parameters () (X := 1);
#scope_file; / #scope_module; / #scope_export;

lib :: #system_library "libc";
fn :: () -> s32 #foreign lib;
fn2 :: () -> s32 #foreign lib "c_name";
mylib :: #library "mylib";
#program_export
#program_export "main"
#c_call
#cpp_method
#no_context
#elsewhere lib
```

---

## 附录 B. 术语表

| 术语 | 含义 |
|---|---|
| 数据作用域 | 文件/模块顶层，声明长期存在、顺序无关 |
| 命令式作用域 | 过程体/块内，按顺序执行，离开即释放 |
| 烘焙（bake） | 编译期为具体类型/值生成专用代码或常量 |
| Preload | 编译器隐式加载的最小标准库 |
| Context | 每线程独立的隐式运行上下文（分配器、日志、临时存储、栈回溯） |
| temp | 线性临时存储分配器，只能整体 reset |
| `Code` | 编译期源码片段值 |
| 宏展开 | `#expand` 过程在调用点展开 |
| `for_expansion` | 自定义容器 `for` 的宏协议 |
| `#modify` | 编译期修正多态参数的钩子 |
| 变体（variant） | `#type,distinct` / `#type,isa` 定义的新类型 |
| Workspace | 编译器中的独立构建单元，拥有独立 Build_Options |
| 消息循环 | 元程序拦截编译器事件（IMPORT/FILE/PHASE/TYPECHECKED/COMPLETE）的机制 |
| note | `@Name` 字符串注解，存于类型信息 |
| intrinsic | 映射到编译器内建指令的过程（memcpy 等） |

---

## 附录 C. 参考来源

### C.1 Wiki 页面

- Home: `https://github.com/Jai-Community/Jai-Community-Library/wiki`
- Getting Started: `https://github.com/Jai-Community/Jai-Community-Library/wiki/Getting-Started`
- Advanced: `https://github.com/Jai-Community/Jai-Community-Library/wiki/Advanced`
- Metaprogramming: `https://github.com/Jai-Community/Jai-Community-Library/wiki/Metaprogramming`
- Modules and Libraries: `https://github.com/Jai-Community/Jai-Community-Library/wiki/Modules-and-Libraries`
- References: `https://github.com/Jai-Community/Jai-Community-Library/wiki/References`

### C.2 book 章节覆盖

| 编号 | 主题 | 本文主要落点 |
|---|---|---|
| 00A–01B | Jai 是什么、设计哲学 | 第 0 章 |
| 02A–02B | 开发环境、命令行选项 | 0.2、19 章 |
| 03A–04E | 编译运行、Preload、内存、启动流程 | 0.3、10、11、14 章 |
| 05A–05B | 常量/变量/类型/操作、标识符反斜杠 | 1、2、3、5 章 |
| 06A–06B | bool/数字类型、时间日期 | 3、22 章 |
| 07A | 变量作用域 | 2.6 |
| 08A–08B | 模块、作用域指令 | 11 章 |
| 09A–10A | 类型深入、指针 | 3、10 章 |
| 11A | 内存分配/释放 | 10 章 |
| 12A–13A | 结构体、联合、枚举 | 8 章 |
| 14A–15A | if/else、while/for | 6 章 |
| 16A | 类型深入（Type_Info） | 3.5、15.10 |
| 17A | 过程 | 7 章 |
| 18A–18C | 数组、有序删除、memcpy | 9 章 |
| 19A–19D | 字符串、命令行、控制台输入、字段名比较 | 9、22 章 |
| 20A | 调试 | 21 章 |
| 21A | 分配器与临时存储 | 10、14 章 |
| 22A | 多态过程 | 12 章 |
| 23A–23B | 多态数组/结构体、`#as` 继承 | 8.7、12 章 |
| 24A | 运算符重载 | 13 章 |
| 25A | Context | 14 章 |
| 26A–26C | 元编程、宏、应用 | 15 章 |
| 27A | 文件 | 22 章 |
| 28A | 内联汇编 | 17 章 |
| 29A | C 互操作 | 18 章 |
| 30A–30B | 集成构建系统 | 19 章 |
| 31A–32A | 线程、进程 | 20 章 |
| 33A–36A | 图形/其他/外部模块/插件 | 22 章、19.5 |
| 37A | 测试 | 21.6 |
| 50A–52A、65A | 游戏示例与应用 | 6、8、9 章示例 |

### C.3 说明

- Wiki 抓取内容以 2026-11-14 的页面为准；Wiki 会持续更新，涉及具体 API 时应以最新页面/模块源码复核。
- book 的示例基于不同 Jai beta 版本，部分 API 名称可能已变化；本文优先采用 Wiki 与较新章节的写法。
- 本文不替代编译器源码；遇到语义细节冲突时，最终以 Jai 编译器实际行为为准（Dai 对齐时需用探针验证）。

---

*文档结束。若与 Jai 编译器实际行为冲突，以编译器实测为准，并回写本文。*
