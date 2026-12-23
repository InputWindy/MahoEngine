#include "Schema.h"
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <Reflect/IReflect.h>

namespace
{
using namespace Maho;
using Test::FDocument;

class FSchemaProvider final : public IModule, public Test::ISchema
{
    TServiceLease<IReflectRegistry> Reflect;
    FName Name;

    FName DocumentName() const noexcept override { return Name; }

    bool Startup(FModuleContext& Context) override
    {
        Reflect = GetReflectRegistry(Context.Services);
        Name = MakeName("Document", Context.Services);
        if (!Reflect || Name.IsNone() || !Context.Services.Register<Test::ISchema>(this))
            return false;
        // No fallible step after publishing the callbacks.
        return TReflectTypeBuilder<FDocument>("Document", 3)
            .Field("Title", &FDocument::Title)
            .FieldArray("Tags", &FDocument::Tags)
            .Register(*Reflect);
    }

    void Shutdown(FModuleContext&) noexcept override
    {
        try
        {
            if (Reflect->UnregisterType(TypeToken<FDocument>()))
                return;
        }
        catch (...) {}
        ReportFatal("Failed to remove the test schema before unloading its array accessors");
    }
};

const char* const Dependencies[] = {"Name", "Reflect", nullptr};
} // namespace

MAHO_IMPLEMENT_MODULE(FSchemaProvider, "TestSchema", Dependencies)
