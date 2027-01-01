# 主机数据列求值

[Maho::ComputeRows](Public/ComputeGraph/Rows.h) 只依赖 `Maho::ComputeExpression`。调用方选定程序输出和有限行区间，再把表达式一次调用所需的实参与捕获分别接到列和固定值。每行只读取相同索引，行号、时间、相机等上下文若参与求值，必须作为真实输入提供。

```cpp
using namespace Maho::Compute;
Expr::FBuilder Builder;
auto X = Builder.Argument("Distance", 1, "metres");
auto K = Builder.Capture("Scale");
Builder.Output("Scaled", X * K);
Expr::FProgram Program;
std::string Error;
if (!Builder.Compile({"Scaled"}, Program, Error)) return false;

const Expr::FValue Distances[]{1.f, 2.f, 3.f};
const FColumn Columns[]{{"Distance", Distances, "metres"}};
const FCapture Captures[]{{"Scale", .5f}};
std::vector<Expr::FValue> Values;
if (!EvaluateRows(Program, Columns, Captures, {1, 2},
                  2 * sizeof(Expr::FValue), Values, Error)) return false;
// Values[0].Data[0] == 1.f, Values[1].Data[0] == 1.5f
```

- **签名。** 仅提供所选输出实际读取的输入。按名称匹配，校验实参与捕获的种类、宽度、语义、主机能力和纯度。列的排列可变。每行检查数值和宽度，任意一行失败时保留原结果。
- **范围。** `{First, Count}` 是所有列的共同子区间，要求非空且每列完整覆盖。结果按行优先，每行依次为 `Program.Outputs()` 中各项。第 `i` 行的第 `j` 项位于 `(i - First) * Program.Outputs().size() + j`。
- **成本。** 同步借用输入。预算约束新结果数组的字节数。调用方持有的旧结果、签名匹配和单行表达式的临时空间另计。只有成功后才替换结果，允许旧结果同时作为输入列。大型数据集由调用方分段。
- **交付。** 一次完整物化可以放在一个计算图节点中。逐行算术由程序求值，调度、归约、事件、版本、恢复和文件格式由各自的上层负责。这个入口只覆盖逐行纯计算。

[充电单元样例](../../../Samples/ComputeFunction/README.md) 共享实时和离线求值定义。[Compute.Function](../../../Tests/Integration/ComputeFunction/Cases.cpp) 覆盖多输出、可变列顺序、无关依赖裁剪、单位错配、区间和预算越界、部分失败后的结果保护。
