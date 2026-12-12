// DogAdoption runs a day at a dog adoption center against one append-only log
// collection and prints the lines each event adds to dogs.log. Then it runs a
// busy year of random arrivals, vaccinations, adoptions and record removals,
// one line each, so the log grows long and compacts itself along the way.
//
//   DogAdoption <data directory> [events in the busy year]
//
// The data directory is emptied first and dogs.log is left in it afterwards.

#include <emberstore/Emberstore.h>
#include <emberstore/TransactionalDatabase.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace emberstore;
namespace fs = std::filesystem;

constexpr auto collectionName = "dogs";
constexpr auto waitingForAHome = "";

struct Dog
{
    std::string name;
    std::string breed;
    int ageInYears = 0;
    bool isVaccinated = false;
    std::string adoptedBy = waitingForAHome;

    MIRO_REFLECT(name, breed, ageInYears, isVaccinated, adoptedBy)
};

constexpr auto biscuitAgeInYears = 3;
constexpr auto mangoAgeInYears = 1;
constexpr auto sirBarksalotAgeInYears = 9;
constexpr auto pickleAgeInYears = 2;
constexpr auto wafflesAgeInYears = 5;

std::string readFileText(const fs::path& file)
{
    auto input = std::ifstream {file, std::ios::binary};
    auto text = std::ostringstream {};
    text << input.rdbuf();
    return text.str();
}

// Prints dogs.log as it grows: each call shows only the bytes added since the
// last one, and the whole file again after a compaction replaced it.
class LogFilePrinter
{
public:
    explicit LogFilePrinter(fs::path fileToPrint)
        : file(std::move(fileToPrint))
    {
    }

    void printLinesAddedBy(std::string_view event)
    {
        const auto text = readFileText(file);
        std::printf("\n== %.*s\n", static_cast<int>(event.size()), event.data());
        std::printf("%s", text.substr(printedByteCount).c_str());
        printedByteCount = text.size();
    }

    void printWholeFileAfter(std::string_view event)
    {
        printedByteCount = 0;
        printLinesAddedBy(event);
        std::printf("   (%zu bytes)\n", printedByteCount);
    }

    std::size_t getPrintedByteCount() const { return printedByteCount; }

private:
    fs::path file;
    std::size_t printedByteCount = 0;
};

void printWhatTheFrontDeskRead(Collection<Dog>& frontDesk)
{
    const auto dogCount = frontDesk.size();
    const auto activity = *frontDesk.logActivity();
    std::printf("   front desk sees %zu dogs after %llu whole-file reads and "
                "%llu lines applied\n",
                dogCount,
                static_cast<unsigned long long>(activity.fullReadCount),
                static_cast<unsigned long long>(activity.appliedLineCount));
}

void printDogsStillWaiting(Collection<Dog>& dogs)
{
    const auto waiting =
        dogs.where([](const Dog& dog) { return dog.adoptedBy == waitingForAHome; })
            .orderBy(&Dog::ageInYears, false)
            .get();
    std::printf("\n== Still waiting for a home, oldest first\n");
    for (const auto& dog: waiting)
    {
        std::printf("   %s, %s, %d years old\n",
                    dog.name.c_str(),
                    dog.breed.c_str(),
                    dog.ageInYears);
    }
}

void runADayAtTheAdoptionCenter(const fs::path& dataRoot)
{
    const auto database =
        Database {dataRoot.string(), Durability::Atomic, Storage::AppendOnlyLog};
    auto dogs = database.collection<Dog>(collectionName);
    auto printer = LogFilePrinter {fs::path {dogs.filePath().str()}};

    dogs.doc("biscuit").set({"Biscuit", "Beagle", biscuitAgeInYears});
    dogs.doc("mango").set({"Mango", "Corgi", mangoAgeInYears});
    dogs.doc("sir-barksalot")
        .set({"Sir Barksalot", "Great Dane", sirBarksalotAgeInYears});
    dogs.doc("pickle").set({"Pickle", "Dachshund", pickleAgeInYears});
    printer.printLinesAddedBy("Four dogs arrive: a header, then one line per set");

    auto frontDesk = database.collection<Dog>(collectionName);
    printWhatTheFrontDeskRead(frontDesk);

    auto pickle = *dogs.doc("pickle").get();
    pickle.isVaccinated = true;
    dogs.doc("pickle").set(pickle);
    printer.printLinesAddedBy(
        "Pickle is vaccinated: a new line, the old one stays as history");

    auto mango = *dogs.doc("mango").get();
    mango.adoptedBy = "the Nguyen family";
    dogs.doc("mango").set(mango);
    printer.printLinesAddedBy("Mango is adopted");

    {
        auto paperwork = TransactionalDatabase {
            dataRoot.string(), Durability::Atomic, Storage::AppendOnlyLog};
        auto& stagedDogs = paperwork.collection<Dog>(collectionName);
        auto biscuit = *stagedDogs.doc("biscuit").get();
        biscuit.adoptedBy = "Priya";
        stagedDogs.doc("biscuit").set(biscuit);
        stagedDogs.doc("pickle").set(
            {"Pickle", "Dachshund", pickleAgeInYears, true, "Priya"});
        stagedDogs.doc("waffles").set({"Waffles", "Poodle", wafflesAgeInYears});
        paperwork.commit();
    }
    printer.printLinesAddedBy(
        "Priya adopts Biscuit and Pickle while Waffles arrives: one "
        "transaction, one line");

    dogs.doc("mango").remove();
    printer.printLinesAddedBy(
        "Mango's record moves to the Nguyens' vet: a remove line");

    printWhatTheFrontDeskRead(frontDesk);
    printDogsStillWaiting(dogs);

    const auto byteCountBeforeCompaction = printer.getPrintedByteCount();
    dogs.compact();
    printer.printWholeFileAfter(
        "Closing time, compact(): the header's generation goes up and one "
        "line holds every dog");
    std::printf("   (%zu bytes before)\n", byteCountBeforeCompaction);

    printWhatTheFrontDeskRead(frontDesk);
}

// With the fixed seed the last automatic compaction is at event 17,667, so the
// year ends with thousands of lines appended since.
constexpr auto defaultBusyYearEventCount = 24'000;
constexpr auto busyYearRandomSeed = std::uint32_t {20261211};
constexpr auto oldestArrivalAgeInYears = 14;
constexpr auto lastLinesShownCount = std::size_t {6};
constexpr auto longestLineShownByteCount = std::size_t {150};

constexpr auto arrivalNames = std::array<std::string_view, 12> {"Noodle",
                                                                "Gravy",
                                                                "Tofu",
                                                                "Beans",
                                                                "Pretzel",
                                                                "Dumpling",
                                                                "Olive",
                                                                "Nacho",
                                                                "Peanut",
                                                                "Truffle",
                                                                "Crumpet",
                                                                "Kevin"};
constexpr auto arrivalBreeds = std::array<std::string_view, 8> {"Labrador",
                                                                "Whippet",
                                                                "Pug",
                                                                "Border Collie",
                                                                "Shiba Inu",
                                                                "Mutt",
                                                                "Samoyed",
                                                                "Chihuahua"};
constexpr auto adopterNames = std::array<std::string_view, 6> {
    "Aroha", "the Okafor family", "Mateo", "Ingrid", "the Tanakas", "Dev"};

enum class ShelterEvent
{
    arrival,
    vaccination,
    adoption,
    recordRemoval,
};

// Arrivals outweigh record removals, so the shelter slowly fills up.
constexpr auto shelterEvents =
    std::array<ShelterEvent, 4> {ShelterEvent::arrival,
                                 ShelterEvent::vaccination,
                                 ShelterEvent::adoption,
                                 ShelterEvent::recordRemoval};
constexpr auto shelterEventWeights = std::array<int, 4> {30, 25, 25, 20};

// Random shelter events, each one write and so one line of dogs.log.
class BusyYear
{
public:
    explicit BusyYear(Collection<Dog>& dogsToUse)
        : dogs(dogsToUse)
        , logFile(dogs.filePath().str())
        , generation(readGenerationAfterCatchingUp(dogs))
        , fileByteCount(fs::file_size(logFile))
    {
    }

    void runEvents(int eventCount)
    {
        for (auto eventNumber = 1; eventNumber <= eventCount; ++eventNumber)
        {
            runEvent(chooseEvent());
            reportCompactionDuringEvent(eventNumber);
        }
    }

private:
    static std::int64_t readGenerationAfterCatchingUp(Collection<Dog>& dogsToRead)
    {
        // size() reads the file, and the generation is 0 until it has been read.
        dogsToRead.size();
        return dogsToRead.logActivity()->generation;
    }

    ShelterEvent chooseEvent()
    {
        auto chooseIndex = std::discrete_distribution<std::size_t> {
            shelterEventWeights.begin(), shelterEventWeights.end()};
        return shelterEvents.at(chooseIndex(random));
    }

    void runEvent(ShelterEvent event)
    {
        if (event == ShelterEvent::vaccination && !waitingIds.empty())
            vaccinateWaitingDog();
        else if (event == ShelterEvent::adoption && !waitingIds.empty())
            adoptWaitingDog();
        else if (event == ShelterEvent::recordRemoval && !adoptedIds.empty())
            dogs.doc(takeRandomId(adoptedIds)).remove();
        else
            admitNewDog();
    }

    void admitNewDog()
    {
        const auto name = std::string {chooseFrom(arrivalNames)};
        const auto id = name + "-" + std::to_string(++arrivalCount);
        auto chooseAge =
            std::uniform_int_distribution<int> {0, oldestArrivalAgeInYears};
        dogs.doc(id).set(
            {name, std::string {chooseFrom(arrivalBreeds)}, chooseAge(random)});
        waitingIds.push_back(id);
    }

    void vaccinateWaitingDog()
    {
        const auto& id = waitingIds.at(chooseIndexBelow(waitingIds.size()));
        auto dog = *dogs.doc(id).get();
        dog.isVaccinated = true;
        dogs.doc(id).set(dog);
    }

    void adoptWaitingDog()
    {
        const auto id = takeRandomId(waitingIds);
        auto dog = *dogs.doc(id).get();
        dog.adoptedBy = std::string {chooseFrom(adopterNames)};
        dogs.doc(id).set(dog);
        adoptedIds.push_back(id);
    }

    void reportCompactionDuringEvent(int eventNumber)
    {
        const auto byteCountBeforeEvent = fileByteCount;
        fileByteCount = fs::file_size(logFile);
        const auto generationAfterEvent = dogs.logActivity()->generation;
        if (generationAfterEvent == generation)
            return;

        generation = generationAfterEvent;
        std::printf("   event %d: the log was more than half history, so this "
                    "write compacted it, %ju -> %ju bytes, generation %lld\n",
                    eventNumber,
                    byteCountBeforeEvent,
                    fileByteCount,
                    static_cast<long long>(generation));
    }

    std::size_t chooseIndexBelow(std::size_t count)
    {
        auto chooseIndex = std::uniform_int_distribution<std::size_t> {0, count - 1};
        return chooseIndex(random);
    }

    template <typename Choices>
    std::string_view chooseFrom(const Choices& choices)
    {
        return choices.at(chooseIndexBelow(choices.size()));
    }

    std::string takeRandomId(std::vector<std::string>& ids)
    {
        std::swap(ids.at(chooseIndexBelow(ids.size())), ids.back());
        auto id = std::move(ids.back());
        ids.pop_back();
        return id;
    }

    Collection<Dog>& dogs;
    fs::path logFile;
    std::int64_t generation;
    std::uintmax_t fileByteCount;
    // A fixed seed keeps the year the same on every run.
    std::mt19937 random {busyYearRandomSeed};
    std::vector<std::string> waitingIds;
    std::vector<std::string> adoptedIds;
    int arrivalCount = 0;
};

std::vector<std::string_view> splitIntoLines(std::string_view text)
{
    auto lines = std::vector<std::string_view> {};
    for (auto lineLength = text.find('\n'); lineLength != std::string_view::npos;
         lineLength = text.find('\n'))
    {
        lines.push_back(text.substr(0, lineLength));
        text.remove_prefix(lineLength + 1);
    }
    return lines;
}

void printLineCutToFit(std::size_t lineNumber, std::string_view line)
{
    const auto shown = line.substr(0, longestLineShownByteCount);
    std::printf(
        "%7zu  %.*s", lineNumber, static_cast<int>(shown.size()), shown.data());
    if (shown.size() < line.size())
        std::printf("... (%zu bytes)", line.size());
    std::printf("\n");
}

void printHowLongTheLogIs(Collection<Dog>& dogs)
{
    const auto text = readFileText(fs::path {dogs.filePath().str()});
    const auto lines = splitIntoLines(text);
    std::printf("\n== dogs.log is now %zu lines and %zu bytes, holding %zu dogs. "
                "Its first two lines and its last %zu:\n",
                lines.size(),
                text.size(),
                dogs.size(),
                lastLinesShownCount);

    constexpr auto firstLinesShownCount = std::size_t {2};
    const auto firstOfLastLines =
        std::max(firstLinesShownCount,
                 lines.size() - std::min(lines.size(), lastLinesShownCount));
    for (auto index = std::size_t {0}; index < lines.size(); ++index)
    {
        if (index < firstLinesShownCount || index >= firstOfLastLines)
            printLineCutToFit(index + 1, lines.at(index));
        else if (index == firstLinesShownCount)
            std::printf("    ...\n");
    }
}

void runABusyYearAtTheAdoptionCenter(const fs::path& dataRoot, int eventCount)
{
    auto dogs =
        Database {dataRoot.string(), Durability::Atomic, Storage::AppendOnlyLog}
            .collection<Dog>(collectionName);
    std::printf("\n== A busy year: %d more events, one line each\n", eventCount);
    BusyYear {dogs}.runEvents(eventCount);
    printHowLongTheLogIs(dogs);
}
} // namespace

int main(int argc, char* argv[])
{
    constexpr auto argumentCountWithoutEventCount = 2;
    constexpr auto argumentCountWithEventCount = 3;
    if (argc != argumentCountWithoutEventCount
        && argc != argumentCountWithEventCount)
    {
        std::fprintf(
            stderr,
            "usage: DogAdoption <data directory> [events in the busy year]\n");
        return 2;
    }
    const auto busyYearEventCount = argc == argumentCountWithEventCount
                                        ? std::stoi(argv[2])
                                        : defaultBusyYearEventCount;

    const auto dataRoot = fs::path {argv[1]};
    fs::remove_all(dataRoot);
    runADayAtTheAdoptionCenter(dataRoot);
    runABusyYearAtTheAdoptionCenter(dataRoot, busyYearEventCount);
    std::printf("\nThe log is at %s\n", (dataRoot / "dogs.log").string().c_str());
    return 0;
}
