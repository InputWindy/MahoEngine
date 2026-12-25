// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Shared RA2 skirmish-AI template definitions (`ai.ini`, map-local `[TaskForces]`,
///        `[ScriptTypes]`, `[TeamTypes]`, `[AITriggerTypes]`).
///
/// The 18-field AITrigger layout matches the shipped `ai.ini` / map tables:
///   ID = Name,Team1,OwnerHouse,TechLevel,ConditionType,ConditionObject,Comparator,
///        StartingWeight,MinimumWeight,MaximumWeight,IsForSkirmish,unused,Side,IsBaseDefense,
///        Team2,EnabledInE,EnabledInM,EnabledInH
///
/// These structures record input fields only. No scripts or trigger actions run here.
#pragma once

#include "RA2IniParser.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ClassicRTS::RA2::Data
{

enum class EAITriggerComparison : std::uint8_t
{
    Less = 0,
    LessOrEqual = 1,
    Equal = 2,
    GreaterOrEqual = 3,
    Greater = 4,
    NotEqual = 5,
    Unknown = 0xFF,
};

/// @brief Decoded `Comparator` field: 32 bytes written as 64 hex characters. The shipped engine
///        consumes the first two little-endian dwords (threshold value, comparison opcode).
struct FRA2AITriggerComparator
{
    std::array<std::uint8_t, 32> Bytes{};
    std::uint8_t ByteCount = 0;
    std::int64_t Number = 0;
    EAITriggerComparison Operator = EAITriggerComparison::Unknown;
    std::string Raw;

    [[nodiscard]] const char* OperatorText() const noexcept
    {
        switch (Operator)
        {
        case EAITriggerComparison::Less: return "<";
        case EAITriggerComparison::LessOrEqual: return "<=";
        case EAITriggerComparison::Equal: return "=";
        case EAITriggerComparison::GreaterOrEqual: return ">=";
        case EAITriggerComparison::Greater: return ">";
        case EAITriggerComparison::NotEqual: return "!=";
        default: return "?";
        }
    }
};

struct FRA2TaskForceUnit
{
    std::int32_t Count = 0;
    std::string Type;
};

struct FRA2TaskForceDef
{
    std::string Id;
    std::string Name;
    std::int32_t Group = -1;
    std::vector<FRA2TaskForceUnit> Units;
};

struct FRA2ScriptAction
{
    std::int32_t Opcode = 0;
    std::int64_t Argument = 0;
};

struct FRA2ScriptTypeDef
{
    std::string Id;
    std::string Name;
    std::vector<FRA2ScriptAction> Actions;
};

struct FRA2TeamTypeDef
{
    std::string Id;
    std::string Name;

    std::int32_t Group = -1;
    std::int32_t Max = 0;
    std::int32_t Priority = 0;
    std::int32_t TechLevel = 0;
    std::int32_t VeteranLevel = 0;

    std::string House;
    std::string Script;
    std::string TaskForce;
    std::string Waypoint;
    std::string Tag;
    std::string TransportWaypoint;

    bool bAggressive = false;
    bool bAnnoyance = false;
    bool bAreTeamMembersRecruitable = false;
    bool bAutocreate = false;
    bool bAvoidThreats = false;
    bool bDroppod = false;
    bool bFull = false;
    bool bGuardSlower = false;
    bool bIonImmune = false;
    bool bIsBaseDefense = false;
    bool bLoadable = false;
    bool bLooseRecruit = false;
    bool bOnTransOnly = false;
    bool bOnlyTargetHouseEnemy = false;
    bool bPrebuild = false;
    bool bRecruiter = false;
    bool bReinforce = false;
    bool bSuicide = false;
    bool bTransportsReturnOnUnload = false;
    bool bUseTransportOrigin = false;
    bool bWhiner = false;
};

struct FRA2AITriggerDef
{
    std::string Id;
    std::array<std::string, 18> Fields{};
    bool bValid = false;

    std::string Name;
    std::string Team1;
    std::string OwnerHouse;
    std::int32_t TechLevel = 0;
    std::int32_t ConditionType = 0;
    std::string ConditionObject;
    FRA2AITriggerComparator Comparator;
    double StartingWeight = 0.0;
    double MinimumWeight = 0.0;
    double MaximumWeight = 0.0;
    std::int32_t IsForSkirmish = 0;
    std::int32_t Unused = 0;
    std::int32_t Side = 0;
    std::int32_t IsBaseDefense = 0;
    std::string Team2;
    std::int32_t EnabledInEasy = 0;
    std::int32_t EnabledInMedium = 0;
    std::int32_t EnabledInHard = 0;
};

/// @brief Parsed set of AI template tables from one INI layer (global `ai.ini` or a map).
struct FRA2AIDefinitionSet
{
    std::vector<FRA2TaskForceDef> TaskForces;
    std::vector<FRA2ScriptTypeDef> ScriptTypes;
    std::vector<FRA2TeamTypeDef> TeamTypes;
    std::vector<FRA2AITriggerDef> AITriggers;

    std::unordered_map<std::string, std::size_t> TaskForceIndex;
    std::unordered_map<std::string, std::size_t> ScriptTypeIndex;
    std::unordered_map<std::string, std::size_t> TeamTypeIndex;
    std::unordered_map<std::string, std::size_t> AITriggerIndex;

    void Clear()
    {
        TaskForces.clear();
        ScriptTypes.clear();
        TeamTypes.clear();
        AITriggers.clear();
        TaskForceIndex.clear();
        ScriptTypeIndex.clear();
        TeamTypeIndex.clear();
        AITriggerIndex.clear();
    }

    [[nodiscard]] std::size_t Count() const noexcept
    {
        return TaskForces.size() + ScriptTypes.size() + TeamTypes.size() + AITriggers.size();
    }

    [[nodiscard]] const FRA2TaskForceDef* FindTaskForce(std::string_view Id_) const
    {
        const auto It = TaskForceIndex.find(Detail::ToLowerAscii(Id_));
        return (It == TaskForceIndex.end()) ? nullptr : &TaskForces[It->second];
    }
    [[nodiscard]] const FRA2ScriptTypeDef* FindScriptType(std::string_view Id_) const
    {
        const auto It = ScriptTypeIndex.find(Detail::ToLowerAscii(Id_));
        return (It == ScriptTypeIndex.end()) ? nullptr : &ScriptTypes[It->second];
    }
    [[nodiscard]] const FRA2TeamTypeDef* FindTeamType(std::string_view Id_) const
    {
        const auto It = TeamTypeIndex.find(Detail::ToLowerAscii(Id_));
        return (It == TeamTypeIndex.end()) ? nullptr : &TeamTypes[It->second];
    }
    [[nodiscard]] const FRA2AITriggerDef* FindAITrigger(std::string_view Id_) const
    {
        const auto It = AITriggerIndex.find(Detail::ToLowerAscii(Id_));
        return (It == AITriggerIndex.end()) ? nullptr : &AITriggers[It->second];
    }
};

namespace AIDetail
{

inline bool ParseComparator(std::string_view Raw, FRA2AITriggerComparator& Out)
{
    Out = FRA2AITriggerComparator{};
    Out.Raw = std::string(Detail::TrimAscii(Raw));
    for (std::size_t I = 0; I + 1u < Out.Raw.size() && Out.ByteCount < Out.Bytes.size(); I += 2u)
    {
        auto HexValue = [](char Ch) -> int
        {
            if (Ch >= '0' && Ch <= '9') { return Ch - '0'; }
            if (Ch >= 'a' && Ch <= 'f') { return Ch - 'a' + 10; }
            if (Ch >= 'A' && Ch <= 'F') { return Ch - 'A' + 10; }
            return -1;
        };
        const int High = HexValue(Out.Raw[I]);
        const int Low = HexValue(Out.Raw[I + 1u]);
        if (High < 0 || Low < 0)
        {
            break;
        }
        Out.Bytes[Out.ByteCount] = static_cast<std::uint8_t>((High << 4) | Low);
        ++Out.ByteCount;
    }
    if (Out.ByteCount >= 8u)
    {
        const std::uint32_t Value = static_cast<std::uint32_t>(Out.Bytes[0]) |
            (static_cast<std::uint32_t>(Out.Bytes[1]) << 8u) |
            (static_cast<std::uint32_t>(Out.Bytes[2]) << 16u) |
            (static_cast<std::uint32_t>(Out.Bytes[3]) << 24u);
        const std::uint32_t Op = static_cast<std::uint32_t>(Out.Bytes[4]) |
            (static_cast<std::uint32_t>(Out.Bytes[5]) << 8u) |
            (static_cast<std::uint32_t>(Out.Bytes[6]) << 16u) |
            (static_cast<std::uint32_t>(Out.Bytes[7]) << 24u);
        Out.Number = static_cast<std::int64_t>(Value);
        switch (Op)
        {
        case 0: Out.Operator = EAITriggerComparison::Less; break;
        case 1: Out.Operator = EAITriggerComparison::LessOrEqual; break;
        case 2: Out.Operator = EAITriggerComparison::Equal; break;
        case 3: Out.Operator = EAITriggerComparison::GreaterOrEqual; break;
        case 4: Out.Operator = EAITriggerComparison::Greater; break;
        case 5: Out.Operator = EAITriggerComparison::NotEqual; break;
        default: Out.Operator = EAITriggerComparison::Unknown; break;
        }
    }
    return Out.ByteCount >= 8u;
}

inline bool ParseAITriggerRow(std::string_view Id_, std::string_view Csv, FRA2AITriggerDef& Out)
{
    Out = FRA2AITriggerDef{};
    Out.Id = std::string(Detail::TrimAscii(Id_));
    const std::vector<std::string> Fields = Detail::SplitCsv(Csv, true, false);
    Out.bValid = (Fields.size() >= 18u);
    for (std::size_t I = 0; I < Out.Fields.size(); ++I)
    {
        if (I < Fields.size())
        {
            Out.Fields[I] = Fields[I];
        }
    }
    if (Fields.size() < 18u)
    {
        return false;
    }
    Out.Name = Fields[0];
    Out.Team1 = Fields[1];
    Out.OwnerHouse = Fields[2];
    std::int64_t Temp = 0;
    if (Detail::TryParseInt64(Fields[3], Temp)) { Out.TechLevel = static_cast<std::int32_t>(Temp); }
    if (Detail::TryParseInt64(Fields[4], Temp)) { Out.ConditionType = static_cast<std::int32_t>(Temp); }
    Out.ConditionObject = Fields[5];
    ParseComparator(Fields[6], Out.Comparator);
    double Weight = 0.0;
    if (Detail::TryParseDouble(Fields[7], Weight)) { Out.StartingWeight = Weight; }
    if (Detail::TryParseDouble(Fields[8], Weight)) { Out.MinimumWeight = Weight; }
    if (Detail::TryParseDouble(Fields[9], Weight)) { Out.MaximumWeight = Weight; }
    if (Detail::TryParseInt64(Fields[10], Temp)) { Out.IsForSkirmish = static_cast<std::int32_t>(Temp); }
    if (Detail::TryParseInt64(Fields[11], Temp)) { Out.Unused = static_cast<std::int32_t>(Temp); }
    if (Detail::TryParseInt64(Fields[12], Temp)) { Out.Side = static_cast<std::int32_t>(Temp); }
    if (Detail::TryParseInt64(Fields[13], Temp)) { Out.IsBaseDefense = static_cast<std::int32_t>(Temp); }
    Out.Team2 = Fields[14];
    if (Detail::TryParseInt64(Fields[15], Temp)) { Out.EnabledInEasy = static_cast<std::int32_t>(Temp); }
    if (Detail::TryParseInt64(Fields[16], Temp)) { Out.EnabledInMedium = static_cast<std::int32_t>(Temp); }
    if (Detail::TryParseInt64(Fields[17], Temp)) { Out.EnabledInHard = static_cast<std::int32_t>(Temp); }
    return true;
}

/// @brief Numeric registry entries sorted by integer key (`[TaskForces]`, `[ScriptTypes]`, ...).
struct FIndexedRegistryEntry
{
    std::int64_t Key = 0;
    std::string Value;
};

inline std::vector<FIndexedRegistryEntry> ReadNumericRegistry(const FRA2IniDocument& Ini, std::string_view SectionName)
{
    std::vector<FIndexedRegistryEntry> Out;
    const FRA2IniSection* Section = Ini.FindSection(SectionName);
    if (Section == nullptr)
    {
        return Out;
    }
    for (const FRA2IniEntry& Entry : Section->Entries)
    {
        std::int64_t Key = 0;
        if (Detail::TryParseInt64(Entry.Key, Key))
        {
            Out.push_back(FIndexedRegistryEntry{ Key, Entry.Value });
        }
    }
    std::sort(Out.begin(), Out.end(), [](const FIndexedRegistryEntry& A, const FIndexedRegistryEntry& B)
    {
        return A.Key < B.Key;
    });
    return Out;
}

inline bool ParseTaskForceSection(const FRA2IniDocument& Ini, std::string_view Id_, FRA2TaskForceDef& Out)
{
    Out = FRA2TaskForceDef{};
    Out.Id = std::string(Id_);
    const FRA2IniSection* Section = Ini.FindSection(Id_);
    if (Section == nullptr)
    {
        return false;
    }
    std::vector<std::pair<std::int64_t, std::string>> UnitEntries;
    for (const FRA2IniEntry& Entry : Section->Entries)
    {
        if (Detail::EqualsIgnoreCaseAscii(Entry.Key, "Name"))
        {
            Out.Name = Entry.Value;
        }
        else if (Detail::EqualsIgnoreCaseAscii(Entry.Key, "Group"))
        {
            std::int64_t Group = 0;
            if (Detail::TryParseInt64(Entry.Value, Group))
            {
                Out.Group = static_cast<std::int32_t>(Group);
            }
        }
        else
        {
            std::int64_t Index = 0;
            if (Detail::TryParseInt64(Entry.Key, Index))
            {
                UnitEntries.emplace_back(Index, Entry.Value);
            }
        }
    }
    std::sort(UnitEntries.begin(), UnitEntries.end(),
        [](const auto& A, const auto& B) { return A.first < B.first; });
    for (const auto& [Index, Value] : UnitEntries)
    {
        (void)Index;
        const std::vector<std::string> Fields = Detail::SplitCsv(Value, true, false);
        if (Fields.size() < 2u)
        {
            continue;
        }
        FRA2TaskForceUnit Unit;
        std::int64_t Count = 0;
        Unit.Count = Detail::TryParseInt64(Fields[0], Count) ? static_cast<std::int32_t>(Count) : 0;
        Unit.Type = Fields[1];
        Out.Units.push_back(std::move(Unit));
    }
    return true;
}

inline bool ParseScriptTypeSection(const FRA2IniDocument& Ini, std::string_view Id_, FRA2ScriptTypeDef& Out)
{
    Out = FRA2ScriptTypeDef{};
    Out.Id = std::string(Id_);
    const FRA2IniSection* Section = Ini.FindSection(Id_);
    if (Section == nullptr)
    {
        return false;
    }
    std::vector<std::pair<std::int64_t, std::string>> ActionEntries;
    for (const FRA2IniEntry& Entry : Section->Entries)
    {
        if (Detail::EqualsIgnoreCaseAscii(Entry.Key, "Name"))
        {
            Out.Name = Entry.Value;
            continue;
        }
        std::int64_t Index = 0;
        if (Detail::TryParseInt64(Entry.Key, Index))
        {
            ActionEntries.emplace_back(Index, Entry.Value);
        }
    }
    std::sort(ActionEntries.begin(), ActionEntries.end(),
        [](const auto& A, const auto& B) { return A.first < B.first; });
    for (const auto& [Index, Value] : ActionEntries)
    {
        (void)Index;
        const std::vector<std::string> Fields = Detail::SplitCsv(Value, true, false);
        if (Fields.empty())
        {
            continue;
        }
        FRA2ScriptAction Action;
        std::int64_t Parsed = 0;
        if (Detail::TryParseInt64(Fields[0], Parsed))
        {
            Action.Opcode = static_cast<std::int32_t>(Parsed);
        }
        if (Fields.size() >= 2u && Detail::TryParseInt64(Fields[1], Parsed))
        {
            Action.Argument = Parsed;
        }
        Out.Actions.push_back(Action);
    }
    return true;
}

inline bool ParseTeamTypeSection(const FRA2IniDocument& Ini, std::string_view Id_, FRA2TeamTypeDef& Out)
{
    Out = FRA2TeamTypeDef{};
    Out.Id = std::string(Id_);
    const FRA2IniSection* Section = Ini.FindSection(Id_);
    if (Section == nullptr)
    {
        return false;
    }
    for (const FRA2IniEntry& Entry : Section->Entries)
    {
        const std::string& Key = Entry.Key;
        const std::string& Value = Entry.Value;
        auto BoolKey = [&](const char* Name, bool& Target)
        {
            if (Detail::EqualsIgnoreCaseAscii(Key, Name))
            {
                bool Parsed = false;
                if (Detail::TryParseBool(Value, Parsed))
                {
                    Target = Parsed;
                }
                return true;
            }
            return false;
        };
        auto IntKey = [&](const char* Name, std::int32_t& Target)
        {
            if (Detail::EqualsIgnoreCaseAscii(Key, Name))
            {
                std::int64_t Parsed = 0;
                if (Detail::TryParseInt64(Value, Parsed))
                {
                    Target = static_cast<std::int32_t>(Parsed);
                }
                return true;
            }
            return false;
        };
        if (Detail::EqualsIgnoreCaseAscii(Key, "Name")) { Out.Name = Value; continue; }
        if (Detail::EqualsIgnoreCaseAscii(Key, "House")) { Out.House = Value; continue; }
        if (Detail::EqualsIgnoreCaseAscii(Key, "Script")) { Out.Script = Value; continue; }
        if (Detail::EqualsIgnoreCaseAscii(Key, "TaskForce")) { Out.TaskForce = Value; continue; }
        if (Detail::EqualsIgnoreCaseAscii(Key, "Waypoint")) { Out.Waypoint = Value; continue; }
        if (Detail::EqualsIgnoreCaseAscii(Key, "Tag")) { Out.Tag = Value; continue; }
        if (Detail::EqualsIgnoreCaseAscii(Key, "TransportWaypoint")) { Out.TransportWaypoint = Value; continue; }

        if (IntKey("Group", Out.Group) || IntKey("Max", Out.Max) || IntKey("Priority", Out.Priority) ||
            IntKey("TechLevel", Out.TechLevel) || IntKey("VeteranLevel", Out.VeteranLevel))
        {
            continue;
        }

        if (BoolKey("Aggressive", Out.bAggressive) || BoolKey("Annoyance", Out.bAnnoyance) ||
            BoolKey("AreTeamMembersRecruitable", Out.bAreTeamMembersRecruitable) ||
            BoolKey("Autocreate", Out.bAutocreate) || BoolKey("AvoidThreats", Out.bAvoidThreats) ||
            BoolKey("Droppod", Out.bDroppod) || BoolKey("Full", Out.bFull) ||
            BoolKey("GuardSlower", Out.bGuardSlower) || BoolKey("IonImmune", Out.bIonImmune) ||
            BoolKey("IsBaseDefense", Out.bIsBaseDefense) || BoolKey("Loadable", Out.bLoadable) ||
            BoolKey("LooseRecruit", Out.bLooseRecruit) || BoolKey("OnTransOnly", Out.bOnTransOnly) ||
            BoolKey("OnlyTargetHouseEnemy", Out.bOnlyTargetHouseEnemy) ||
            BoolKey("Prebuild", Out.bPrebuild) || BoolKey("Recruiter", Out.bRecruiter) ||
            BoolKey("Reinforce", Out.bReinforce) || BoolKey("Suicide", Out.bSuicide) ||
            BoolKey("TransportsReturnOnUnload", Out.bTransportsReturnOnUnload) ||
            BoolKey("UseTransportOrigin", Out.bUseTransportOrigin) ||
            BoolKey("Whiner", Out.bWhiner))
        {
            continue;
        }
    }
    return true;
}

inline void ParseGlobalAIDefinitions(const FRA2IniDocument& Ini, FRA2AIDefinitionSet& Out)
{
    Out.Clear();

    for (const FIndexedRegistryEntry& RegistryEntry : ReadNumericRegistry(Ini, "TaskForces"))
    {
        FRA2TaskForceDef Def;
        if (ParseTaskForceSection(Ini, RegistryEntry.Value, Def))
        {
            Out.TaskForceIndex.try_emplace(Detail::ToLowerAscii(Def.Id), Out.TaskForces.size());
            Out.TaskForces.push_back(std::move(Def));
        }
    }
    for (const FIndexedRegistryEntry& RegistryEntry : ReadNumericRegistry(Ini, "ScriptTypes"))
    {
        FRA2ScriptTypeDef Def;
        if (ParseScriptTypeSection(Ini, RegistryEntry.Value, Def))
        {
            Out.ScriptTypeIndex.try_emplace(Detail::ToLowerAscii(Def.Id), Out.ScriptTypes.size());
            Out.ScriptTypes.push_back(std::move(Def));
        }
    }
    for (const FIndexedRegistryEntry& RegistryEntry : ReadNumericRegistry(Ini, "TeamTypes"))
    {
        FRA2TeamTypeDef Def;
        if (ParseTeamTypeSection(Ini, RegistryEntry.Value, Def))
        {
            Out.TeamTypeIndex.try_emplace(Detail::ToLowerAscii(Def.Id), Out.TeamTypes.size());
            Out.TeamTypes.push_back(std::move(Def));
        }
    }
    const FRA2IniSection* TriggerSection = Ini.FindSection("AITriggerTypes");
    if (TriggerSection != nullptr)
    {
        for (const FRA2IniEntry& Entry : TriggerSection->Entries)
        {
            FRA2AITriggerDef Def;
            if (ParseAITriggerRow(Entry.Key, Entry.Value, Def))
            {
                Out.AITriggerIndex.try_emplace(Detail::ToLowerAscii(Def.Id), Out.AITriggers.size());
                Out.AITriggers.push_back(std::move(Def));
            }
        }
    }
    std::sort(Out.AITriggers.begin(), Out.AITriggers.end(),
        [](const FRA2AITriggerDef& A, const FRA2AITriggerDef& B) { return A.Id < B.Id; });
    Out.AITriggerIndex.clear();
    for (std::size_t I = 0; I < Out.AITriggers.size(); ++I)
    {
        Out.AITriggerIndex.try_emplace(Detail::ToLowerAscii(Out.AITriggers[I].Id), I);
    }
}

} // namespace AIDetail

} // namespace ClassicRTS::RA2::Data
