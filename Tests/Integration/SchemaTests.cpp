#include "Schema.h"
#include "HistoryCleanup.h"
#include <Archive/IArchive.h>
#include <EntryPoint.h>
#include <Reflect/IReflect.h>
#include <Transaction/ITransaction.h>

#include <atomic>
#include <stdexcept>

namespace
{
using namespace Maho;
#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

class FSchemaTest final : public FEngineBase
{
    int OnRun() override
    {
        auto Schema = GetService<Test::ISchema>();
        auto Pool = GetNamePool();
        auto Reflect = GetReflectRegistry();
        auto Archive = GetArchiveService();
        auto History = GetTransactionService();
        EXPECT(Schema && Pool && Reflect && Archive && History);
        EXPECT(NameToString(Schema->DocumentName()) == "Document");
        EXPECT(Reflect->HasType(TypeToken<Test::FDocument>()));

        std::vector<FName> Names(2048);
        auto& Tasks = TaskSystem();
        Tasks.Advance(1);
        // Only this test owns the temporary registration. Concurrent readers
        // must get a complete copy or a miss, even while it is being removed.
        struct FTemporary { std::int32_t Value = 0; };
        std::atomic<bool> Valid{true};
        const auto Batch = Tasks.ParallelFor("Intern", Names.size(), 16, [&](FTaskBuilder& Builder) {
            auto Out = Builder.WriteSpan(Names);
            return [Out, &Valid](std::size_t Begin, std::size_t End) {
                auto Local = GetNamePool();
                auto Registry = GetReflectRegistry();
                if (!Local || !Registry)
                {
                    Valid = false;
                    return;
                }
                for (auto i = Begin; i < End; ++i)
                {
                    Out[i] = Local->Intern(std::to_string(i % 32));
                    FReflectTypeDesc Desc;
                    if (Registry->GetTypeDesc(TypeToken<FTemporary>(), Desc) &&
                        (Desc.TypeName != "Temporary" || !Desc.FindField("Value")))
                        Valid = false;
                }
            };
        });
        EXPECT(Batch.IsValid());
        try
        {
            TReflectTypeBuilder<FTemporary> Builder("Temporary");
            Builder.Field("Value", &FTemporary::Value);
            for (int i = 0; i < 128; ++i)
            {
                EXPECT(Builder.Register(*Reflect));
                EXPECT(Reflect->UnregisterType(TypeToken<FTemporary>()));
            }
        }
        catch (...)
        {
            Tasks.Wait(Batch);
            throw;
        }
        Tasks.Wait(Batch);
        EXPECT(Valid && Pool->Count() == 33 && Reflect->GetTypeCount() == 1);
        for (std::size_t i = 0; i < Names.size(); ++i)
            EXPECT(Names[i] == Names[i % 32] && Pool->Resolve(Names[i]) == std::to_string(i % 32));

        const Test::FDocument Original{"章节", {"one", "二"}};
        std::string Json;
        EXPECT(Archive->SerializeJson(Original, Json).bSucceeded);
        Test::FDocument Copy;
        const Test::FHistoryCleanup Cleanup{*History};
        const auto Read = Archive->DeserializeJson(Copy, Json);
        EXPECT(Read.bSucceeded && Read.SourceVersion == 3 && Copy == Original);
        std::vector<std::byte> Before;
        EXPECT(History->CaptureReflectedBefore(Copy, Before));
        Copy.Tags.push_back("new");
        EXPECT(History->RecordReflectedChange(Copy, Before, "Tags"));
        EXPECT(History->Undo() && Copy == Original);
        EXPECT(History->Redo() && Copy.Tags.size() == 3 && Copy.Tags.back() == "new");
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FSchemaTest)
