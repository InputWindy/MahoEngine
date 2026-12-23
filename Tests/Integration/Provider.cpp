#include "ProviderFixture.h"

namespace
{
struct FConstant final : Test::IValue
{
    static constexpr char Id = 'D';
    int Read() const noexcept override { return 42; }
};
using FProvider = Test::TProvider<FConstant>;
} // namespace

MAHO_IMPLEMENT_MODULE(FProvider, "Provider", nullptr)
