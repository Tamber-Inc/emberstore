// DogAdoption runs a day at a dog adoption center against one append-only log
// collection and prints the lines each event adds to dogs.log. Then it runs a
// busy year of random arrivals, vaccinations, adoptions and record removals,
// one line each, so the log grows long and compacts itself along the way.
//
//   DogAdoption <data directory> [events in the busy year]
//
// The data directory is emptied first and dogs.log is left in it afterwards.

#include "ShelterDemo.h"

#include <cstdio>
#include <filesystem>
#include <string>

namespace
{
void runFullAdoptionDemo(const dog_adoption::BusyYearRequest& request)
{
    std::filesystem::remove_all(request.dataRoot);
    dog_adoption::runADayAtTheAdoptionCenter(request.dataRoot);
    dog_adoption::runABusyYearAtTheAdoptionCenter(request);
    std::printf("\nThe log is at %s\n",
                (request.dataRoot / "dogs.log").string().c_str());
}
} // namespace

int main(int argc, char* argv[])
{
    constexpr auto argumentCountWithoutEventCount = 2;
    constexpr auto argumentCountWithEventCount = 3;
    constexpr auto usageExitCode = 2;
    if (argc != argumentCountWithoutEventCount
        && argc != argumentCountWithEventCount)
    {
        std::fprintf(
            stderr,
            "usage: DogAdoption <data directory> [events in the busy year]\n");
        return usageExitCode;
    }

    auto request = dog_adoption::BusyYearRequest {
        std::filesystem::path {argv[1]}, dog_adoption::defaultBusyYearEventCount};
    if (argc == argumentCountWithEventCount)
        request.eventCount = std::stoi(argv[2]);

    runFullAdoptionDemo(request);
    return 0;
}
