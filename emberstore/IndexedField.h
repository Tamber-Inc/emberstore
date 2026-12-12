#pragma once

#include <concepts>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace emberstore
{
// Describes one secondary lookup field extracted from a stored document T.
// Returning std::nullopt omits the document from that secondary index table.
template <typename T>
struct IndexedField
{
    using Extractor = std::function<std::optional<std::string>(const T&)>;

    std::string name;
    Extractor extractValue;
};

template <typename T>
IndexedField<T> indexedField(std::string name, std::string T::* member)
{
    return IndexedField<T> {std::move(name),
                            [member](const T& value) -> std::optional<std::string>
                            { return value.*member; }};
}

template <typename T>
IndexedField<T> indexedField(std::string name,
                             std::optional<std::string> T::* member)
{
    return IndexedField<T> {std::move(name),
                            [member](const T& value) -> std::optional<std::string>
                            { return value.*member; }};
}

template <typename T, typename Fn>
    requires(!std::is_member_pointer_v<std::decay_t<Fn>>)
IndexedField<T> indexedField(std::string name, Fn&& extractor)
{
    return IndexedField<T> {
        std::move(name),
        [extract = std::forward<Fn>(extractor)](
            const T& value) -> std::optional<std::string>
        {
            auto extracted = extract(value);
            using Result = std::decay_t<decltype(extracted)>;
            if constexpr (std::same_as<Result, std::optional<std::string>>)
            {
                return extracted;
            }
            else if constexpr (std::same_as<Result, std::optional<std::string_view>>)
            {
                if (!extracted)
                    return std::nullopt;
                return std::string {*extracted};
            }
            else
            {
                return std::string {std::move(extracted)};
            }
        }};
}
} // namespace emberstore
