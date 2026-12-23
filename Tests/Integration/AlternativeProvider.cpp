#include "ProviderFixture.h"

namespace
{
struct FStoredValue final : Test::IValue
{
    static constexpr char Id = 'A';
    int Read() const noexcept override { return Value; }
    const int Value = 42;
};
using FAlternative = Test::TProvider<FStoredValue>;
} // namespace

MAHO_IMPLEMENT_MODULE(FAlternative, "Provider", nullptr)
