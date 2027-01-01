# 同源函数求值

[冻结边界](../../../Docs/ComputationFreeze.md) · [CPU 与图绑定](../../../Tests/Integration/ComputeExpression/Cases.cpp) · [设备计算](../../../Tests/Integration/ComputeExpressionDevice/Cases.cpp) · [逐列求值](../Rows/Public/ComputeGraph/Rows.h)

## 最短路径

仅链接 `Maho::ComputeExpression`。输入是单精度标量或 2–4 分量向量。函数用普通 C++ 组合，符号值的运算构造局部指令。只在确定所需输出、执行目标或静态选项时编译。动态数据通过实参和捕获输入传入。

```cpp
#include <ComputeGraph/Expression.h>
using namespace Maho::Compute::Expr;

bool Weight(float X, float Strength, float& Result, std::string& Error)
{
    FBuilder Builder;
    auto Distance = Builder.Argument("Distance",1,"meters");
    auto Gain = Builder.Capture("Gain");
    auto W = Saturate(1.f - Abs(Distance) / 2.f);
    Builder.Output("Intensity", W * W * Gain);
    FProgram Program;
    if (!Builder.Compile({"Intensity"}, Program, Error)) return false;
    const FValue Inputs[]{X,Strength};
    FValue Output[1];
    if (!Program.Evaluate(Inputs, Output, Error)) return false;
    Result = Output[0].Data[0];
    return true;
}
```

在循环外建好程序后可复制或并发只读调用。单行调用用局部寄存器，超过 48 条指令可给每个工作线程传入独立的 `FWorkspace` 回收大数组。批量列入口 `Maho::ComputeRows` 按名与语义匹配列和捕获，显式检查范围和结果预算。结果按行、输出请求顺序展开。任意一行失败不会替换先前数据。

### 各层的工作

- 声明顺序确定输入 ABI。编译后只保留能到达所需输出的输入，按 `Program.Inputs()` 提供。输出以请求顺序排列。输入定义、名称唯一性和宽度在建图时检查，算术错误只影响被选择的相关输出。稳定的程序修订包括类型、语义标签、指令布线、常量和所选输出。无关分支以及同一组有序实参下两个操作数的构造先后不影响修订。修订不含绑定的值。离线身份还需要实际输入内容、采样范围和 Codec 规则。
- `FSignature::Accepts` 只检验声明。领域填写语义标签，核对调用方可供应的输入、目标与效果上限。写入不能进入纯函数或内联着色路径。原生内核内部、副作用与数值保证仍归作者验证。
- 在执行图交付只读函数时链接 `Maho::ComputeBinding`，包含 [BoundFunction.h](Public/ComputeGraph/BoundFunction.h)。用 `Graph.Input<FValue>("H", false, "meters", 1)` 或 `FKernelDesc` 在生产端声明语义与宽度。未声明的语义只能匹配无标签输入。宽度为零表示运行时检查实际值。捕获描述中的非空标签仅追加校验，无法替代生产端声明。只检查活跃捕获，外图活跃端口在加边前拒绝，允许改正后重试。
- `FBoundFunction::SourceSignature()` 保留程序及所有活跃捕获，`Signature()` 仅描述绑定后 CPU 调用需要的实参，按声明顺序传入。两者的修订均标识原算法，实际数值版本由图中捕获决定。更换输入不会改变已发布的旧函数。函数结果端口禁止外部覆盖，换算法需重新建图。普通值端口仍可按其契约替换。设备资源由所属宿主另行绑定。
- `EmitGLSL` 接收按名匹配的活跃输入表达式和按序输出左值。保持局部声明在独立作用域内。名称前缀 `exprLocal` 保留给生成器。宿主提供可信的纯右值和互不别名的可写输出，校验声明、资源合法性、实际阶段和最终编译结果。生成器不解析任意 GLSL，也不会创建 Pass。示例见[组合几何](../../../Tests/Integration/ComputeDeform/README.md)。
- 四则运算、最小最大值允许标量广播，点积要求等宽。静态分支由 C++ 在构建时选择，可覆盖参数的默认值不能用于删边。当前没有运行时跳转或通用脚本解释器。CPU 拒绝非有限数、零除、负数开方和非有限中间结果。设备运算要求调用者保证合法数值域，按目标精度对照。不能从同一表达式推出跨后端逐位一致。
