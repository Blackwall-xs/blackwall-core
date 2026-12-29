// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

// The unbuffered `ReadFile` fallback for guest file handles.
//
// A title opens its data files with `FILE_FLAG_NO_BUFFERING`, which the
// console honours and which the host turns into a contract: every read must
// be sector aligned and must not reach past the end of the file, and a read
// that breaks either rule fails with `ERROR_INVALID_PARAMETER` instead of
// returning a short count. A title built for the console does not expect
// that, so an unaligned or past-EOF read kills the boot where the console
// gave it bytes or an end of file.
//
// The runner records every handle a guest opens with that flag. When a read
// on such a handle fails with `ERROR_INVALID_PARAMETER`, the file is
// reopened buffered (`ReOpenFile` with no flags), the read is replayed on
// the buffered handle, and the result is handed back in the shape the
// caller asked for: synchronous reads answer through the out parameter,
// overlapped reads complete the caller's `OVERLAPPED` (status, byte count,
// event) exactly as a completed host request would.
//
// The original unbuffered handle cannot take the replay's position with it:
// the host refuses to move an unbuffered handle's file pointer by an
// unaligned distance at all, so a synchronous replay that consumed an
// unaligned count could never advance it. The record therefore keeps the
// fallback's own logical position, started where the original handle stood
// and advanced by every synchronous replay; a replay starts from whichever
// of that and the original handle's live position is further, so a read the
// original handle answered natively (an aligned one, which moves its own
// pointer) and an aligned seek the guest performed itself are both
// followed. A backward seek below the logical position while it is ahead is
// the one case this cannot see, and it is stated as an honest gap where the
// stage is documented.

namespace blackwall::runtime::unbuffered_file {

#if defined(_WIN32)
// Called by the CreateFile hooks for every handle a guest opens. Handles
// opened without `FILE_FLAG_NO_BUFFERING` are ignored; the rest are
// remembered with the access and share mode a buffered reopen needs.
void NoteGuestOpen(HANDLE handle, DWORD desired_access, DWORD share_mode, DWORD flags);

// Called by the CloseHandle hook before the host closes a guest handle, so
// the buffered reopen (when one was made) does not outlive the file.
void NoteGuestClose(HANDLE handle);

// The ReadFile hook's fallback. Returns false when the caller must report
// the host's own failure untouched (the handle is not a recorded
// `FILE_FLAG_NO_BUFFERING` handle, or no buffered reopen was possible).
// Returns true when the fallback completed the call itself and set
// `*out_result` plus the thread's last error for it.
bool TryBufferedFallback(HANDLE file, LPVOID buffer, DWORD length, LPDWORD read,
                         LPOVERLAPPED overlapped, BOOL* out_result);
#endif

// How many guest handles are recorded right now. Drops to zero as the guest
// closes them; a count that stays up after teardown is a leak of a handle
// this module opened.
size_t RegisteredHandleCount();

// How many reads have been served by a buffered reopen so far.
uint64_t FallbackCount();

// Test support: forget every recorded handle and close the buffered reopens
// this process still holds. The test opens real files and this is how it
// leaves the table empty for the next section.
void ResetForTest();

}  // namespace blackwall::runtime::unbuffered_file
