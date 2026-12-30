#pragma once

#include <filesystem>
#include <memory>
#include <string_view>

namespace Maho::Skirmish
{
class FCatalog;
struct FScreen;
struct FView;
// Owns the application's audio device session. Tests select the offline mixer.
// All calls are on the host driver, including destruction before module teardown.
class FSoundBank final
{
  public:
    explicit FSoundBank(const std::filesystem::path& Content, bool bHeadless = false);
    ~FSoundBank();
    FSoundBank(const FSoundBank&) = delete;
    FSoundBank& operator=(const FSoundBank&) = delete;
    void Play(std::string_view ID);
    void Update(const FCatalog& Data, const FScreen& Screen, const FView& View);

  private:
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
};
} // namespace Maho::Skirmish
