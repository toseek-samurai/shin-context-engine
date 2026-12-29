#pragma once
#include <cstdint>
#include <string_view>

namespace shin::context {
// Each bit describes one observable operation. Multiple spellings of an
// operation cannot increase its weight. No project vocabulary lives here.
using BehaviorMask = std::uint64_t;
BehaviorMask source_behavior(std::string_view code);
// A direct call spelling through its opening parenthesis. Excludes arguments.
BehaviorMask call_behavior(std::string_view call);
BehaviorMask requested_behavior(std::string_view question);
struct BehaviorWord {
    BehaviorMask all, specific;
};
BehaviorWord behavior_word(std::string_view word);
BehaviorMask behavior_subjects(BehaviorMask mask);
BehaviorMask specific_behaviors(BehaviorMask mask);
int behavior_score(BehaviorMask wanted, BehaviorMask found);
} // namespace shin::context
