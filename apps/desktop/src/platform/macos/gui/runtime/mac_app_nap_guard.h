#ifndef _MAC_APP_NAP_GUARD_H_
#define _MAC_APP_NAP_GUARD_H_

namespace crossdesk {

// Prevents macOS App Nap and timer coalescing while a low-latency screen
// sharing session is active. Returns an opaque activity token to be released
// with EndMacLatencyCriticalActivity().
void* BeginMacLatencyCriticalActivity(const char* reason);
void EndMacLatencyCriticalActivity(void* token);

}  // namespace crossdesk

#endif  // _MAC_APP_NAP_GUARD_H_
