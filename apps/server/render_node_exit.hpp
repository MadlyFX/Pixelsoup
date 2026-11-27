#pragma once

namespace mediaserver::app {

// The exit status of a render process whose card was reassigned or switched
// off mid-show. Its agent starts a fresh process at once, which stands by or
// opens the outputs of the card the machine is now bound to.
inline constexpr int render_node_rejoin_exit_code = 75;

} // namespace mediaserver::app
