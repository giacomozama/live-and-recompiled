#pragma once

namespace eject {

// any thread: the first player of a match sits in a vehicle that can only be left by the ejection (an aircraft in the air),
// and holding B (the crouch key on a keyboard) would do it now; false otherwise (see eject.cpp)
bool Ready();

}  // namespace eject
