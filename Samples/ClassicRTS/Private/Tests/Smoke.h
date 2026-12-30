#pragma once
#include "UI/Controller.h"
namespace Maho::Skirmish
{
void RunQuickStart(std::string_view Script);
void VerifyStorm(const FCatalog& Data);
void VerifyEconomy(const FCatalog& Data);
void VerifyTransport(const FCatalog& Data);
void VerifyInteraction(const FCatalog& Data);
void VerifyCommandInput(const FCatalog& Data);
void VerifyFooter(const FCatalog& Data);
void VerifyBindings(const FCatalog& Data);
void VerifyRoutes(const FCatalog& Data);
void VerifySight(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyDetection(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyDeployment(const FCatalog& Data, const std::filesystem::path& Content);
void VerifySales(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyHospital(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyRecovery(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyEmergency(const FCatalog& Data);
using FSupportFrames = std::map<std::string, FView>;
void VerifySupport(const FCatalog& Data, const std::filesystem::path& Content, FSupportFrames& Frames);
void VerifyParasites(const FCatalog& Data, const std::filesystem::path& Content, FSupportFrames& Frames);
void VerifyScore(const FCatalog& Data, const std::filesystem::path& Content);
void TestDeparture(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyPlots(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyCommander(const FCatalog& Data, const std::filesystem::path& Content, const std::string& Script);
void VerifyAutoRepair(const FCatalog& Data, const std::filesystem::path& Content, const std::string& Script);
void VerifyIntelligence(const FCatalog& Data, const std::filesystem::path& Content, const std::string& Script);
void VerifyProductionQueue(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyTraffic(const FCatalog& Data);
void VerifyForce(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyOutcome(const FCatalog& Data);
void VerifyReference(const FCatalog& Data, const std::filesystem::path& Content);
void VerifyMaps(FCatalog& Data, const std::string& Script);
void VerifyOpenings(FCatalog& Data, const std::filesystem::path& Content, const std::string& Script);
void VerifySaves(const FCatalog& Data, const std::string& Script);
void VerifyNavigation(FCatalog& Data, const std::string& Script);
class FDisplay;
class FPainter;
void VerifyPicking(FCatalog& Data, const std::string& Script, FPainter& Painter);
void VerifyResize(FController& Game, FDisplay& Display, const std::function<bool()>& Render);
void VerifySockets(std::string_view Name, const std::vector<std::uint8_t>& Pixels);
void Smoke(FController& Game, const FCatalog& Data, const std::function<void(std::string_view)>& Capture,
           bool LongTest);
} // namespace Maho::Skirmish
