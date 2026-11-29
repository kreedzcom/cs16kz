#pragma once

#include <optional>
#include <string_view>

enum class KzQueueApproval { Waiting, Retire, Send };

constexpr bool kz_same_approval(std::string_view captured, std::string_view current)
{
    return !captured.empty() && captured == current;
}

constexpr KzQueueApproval kz_queue_approval(std::string_view captured, std::optional<std::string_view> confirmed)
{
    if (captured.empty()) return KzQueueApproval::Retire;
    if (!confirmed) return KzQueueApproval::Waiting;
    return kz_same_approval(captured, *confirmed) ? KzQueueApproval::Send : KzQueueApproval::Retire;
}
