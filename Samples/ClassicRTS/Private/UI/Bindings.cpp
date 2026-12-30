#include "UI/Bindings.h"

#include <algorithm>
#include <iterator>

namespace Maho::Skirmish
{
namespace
{
using K = HAL::EKey;
struct FActionLabel
{
    char Default;
    std::string_view Normal, Classic{};
};

// Keep settings.js action order stable across the two control schemes.
constexpr FActionLabel Actions[] = {
    {'D', "部署物件"},           {'X', "分散"},                    {'S', "物件停止"},
    {'G', "警戒"},               {'A', "攻擊移動"},                {'H', "回到基地"},
    {'P', "選取作戰部隊"},       {'T', "選擇同類"},                {'Z', "路徑點"},
    {'Q', "建築"},               {'W', "防禦及特殊武器"},          {'E', "步兵"},
    {'R', "戰車和飛機"},         {'L', "出售"},                    {'K', "修理"},
    {'B', "生命值", "配置心靈信標"}, {'M', "切換音效", "上一個物件"}, {'F', "全螢幕", "跟隨選取目標"},
    {'N', "下一個物件"},         {'U', "依生命值選取"},            {'Y', "依等級選取"},
    {'C', "全體歡呼"},
};
static_assert(std::size(Actions) == FBindings::Count);
static_assert(int(K::Z) - int(K::A) == 'Z' - 'A');

bool LetterKey(char Value)
{
    return Value >= 'A' && Value <= 'Z';
}

int ActionIndex(char Letter)
{
    for (int I = 0; I < FBindings::Count; ++I)
        if (Actions[I].Default == Letter) return I;
    return -1;
}
} // namespace

FBindings::FBindings()
{
    for (int I = 0; I < Count; ++I) Letters[I] = Actions[I].Default;
}

std::string_view FBindings::Label(int Index, bool Classic) const
{
    if (Index < 0 || Index >= Count) return {};
    const auto& Item = Actions[Index];
    return Classic && !Item.Classic.empty() ? Item.Classic : Item.Normal;
}

char FBindings::Key(int Index) const
{
    return Index >= 0 && Index < Count ? Letters[Index] : '\0';
}

int FBindings::Find(char Letter) const
{
    const auto It = std::find(Letters.begin(), Letters.end(), Letter);
    return It == Letters.end() ? -1 : int(It - Letters.begin());
}

void FBindings::Assign(int Index, char Letter)
{
    if (Index < 0 || Index >= Count || !LetterKey(Letter)) return;
    const int Other = Find(Letter);
    if (Other >= 0) Letters[Other] = Letters[Index];
    Letters[Index] = Letter;
}

void FBindings::Restore(std::string_view Saved)
{
    // Reserve all valid entries first. A missing earlier entry must not
    // displace a later saved key, even when it holds that entry's default.
    std::array<bool, 26> Used{};
    Letters.fill(0);
    for (int I = 0; I < Count && std::size_t(I) < Saved.size(); ++I)
    {
        const char C = Saved[I];
        if (!LetterKey(C) || Used[C - 'A']) continue;
        Letters[I] = C;
        Used[C - 'A'] = true;
    }
    for (int I = 0; I < Count; ++I)
    {
        if (Letters[I]) continue;
        char C = Actions[I].Default;
        if (Used[C - 'A']) C = char('A' + (std::find(Used.begin(), Used.end(), false) - Used.begin()));
        Letters[I] = C;
        Used[C - 'A'] = true;
    }
}

K FBindings::Action(K Input) const
{
    if (Input < K::A || Input > K::Z) return Input;
    const int Index = Find(char('A' + int(Input) - int(K::A)));
    return Index < 0 ? K::Unknown : K(int(K::A) + Actions[Index].Default - 'A');
}

K FBindings::Physical(K Command) const
{
    if (Command < K::A || Command > K::Z) return Command;
    const int Index = ActionIndex(char('A' + int(Command) - int(K::A)));
    return Index < 0 ? K::Unknown : K(int(K::A) + Letters[Index] - 'A');
}

std::string FBindings::Hint(std::string_view Text) const
{
    std::string Result(Text);
    for (std::size_t I = 1; I + 1 < Text.size(); ++I)
    {
        if (Text[I - 1] != '(' || Text[I + 1] != ')' || !LetterKey(Text[I])) continue;
        if (const int Index = ActionIndex(Text[I]); Index >= 0) Result[I] = Letters[Index];
    }
    return Result;
}
} // namespace Maho::Skirmish
