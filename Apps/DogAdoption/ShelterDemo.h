#pragma once

#include <Miro/Reflect.h>

#include <filesystem>
#include <string>

namespace dog_adoption
{
inline constexpr auto collectionName = "dogs";
inline constexpr auto waitingForAHome = "";
inline constexpr auto defaultBusyYearEventCount = 24'000;

struct Dog
{
    std::string name;
    std::string breed;
    int ageInYears = 0;
    bool isVaccinated = false;
    std::string adoptedBy = waitingForAHome;

    MIRO_REFLECT(name, breed, ageInYears, isVaccinated, adoptedBy)
};

struct BusyYearRequest
{
    std::filesystem::path dataRoot;
    int eventCount = defaultBusyYearEventCount;
};

void runADayAtTheAdoptionCenter(const std::filesystem::path& dataRoot);
void runABusyYearAtTheAdoptionCenter(const BusyYearRequest& request);
} // namespace dog_adoption
