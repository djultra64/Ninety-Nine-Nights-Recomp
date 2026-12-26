#pragma once

namespace rex {
class SettingOwner;
}  // namespace rex

namespace n3::recomp {

// The n3.* settings the frame rate hooks read. The host registers them before
// the command line applies.
rex::SettingOwner& FrameRateSettings();

// Whether the guest has a movie open, which paces itself.
bool MovieOpen();
// Forgets what the hooks remember of the running title, before it unloads.
void ResetTitleState();

}  // namespace n3::recomp
