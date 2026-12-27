#include <kin/anim/events.hpp>

#include <utility>

namespace kin {

void AnimationEventDispatch::on(std::string channel, EventInterpreter fn) {
    _channels[std::move(channel)] = std::move(fn);
}

bool AnimationEventDispatch::dispatch(EcsEntity target, const AnimationEvent& event) const {
    const auto found = _channels.find(event.channel);
    if (found == _channels.end()) return false;
    found->second(target, event);
    return true;
}

} // namespace kin
