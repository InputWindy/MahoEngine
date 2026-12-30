#pragma once

#include <Core/HAL/Window.h>
#include <array>
#include <string>
#include <string_view>

namespace Maho::Skirmish
{
// An action keeps its original letter when the player changes the key
// that triggers it. The same mapping handles held keys and one-shot input.
struct FBindings
{
    static constexpr int Count = 22;

    FBindings();
    bool operator==(const FBindings&) const = default;
    [[nodiscard]] std::string_view Label(int Index, bool Classic) const;
    [[nodiscard]] char Key(int Index) const;
    [[nodiscard]] int Find(char Letter) const;
    void Assign(int Index, char Letter);
    void Restore(std::string_view Saved);
    [[nodiscard]] HAL::EKey Action(HAL::EKey Input) const;
    [[nodiscard]] HAL::EKey Physical(HAL::EKey Command) const;
    [[nodiscard]] std::string Hint(std::string_view Text) const;

  private:
    std::array<char, Count> Letters{};
};
} // namespace Maho::Skirmish
