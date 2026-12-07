// Motion blur on/off (GitHub #11).
//
// The blur the player sees is not UE3's stock MotionBlurEffect. Swordfish's Uber composite (82D7E850) reads the object velocity
// buffer or reconstructs camera motion from depth, then filters the sharp scene before the DoF mix. UE3's own switch
// (SystemSettings MotionBlur, bAllowMotionBlur) only turns off the stock effect and leaves this blur on, so it can't be used.
//
// The guest upload at 82D7DDD0 takes Amount in f1 and MaxVelocity in f2.
// The object draw has already applied Amount and the primitive's MotionBlurScale, so the composite also needs a zero decode range.
// n1 reads the active Uber effect from the view and skips the velocity pass when blur is off.
#include <cstdint>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>

#include "motion_blur.h"

REXCVAR_DEFINE_STRING(motion_blur, "classic", "bots/Display",
                      "Motion blur: off, classic (the game's original blur), or enhanced (depth-aware object and animation "
                      "blur on the new renderer). The old renderer defaults to Classic when Enhanced is selected.");

extern "C" void __imp__sub_82D7DDD0(PPCContext& __restrict ctx, uint8_t* base);

extern "C" void sub_82D7DDD0(PPCContext& __restrict ctx, uint8_t* base) {
  if (bots::ParseMotionBlur(rex::cvar::GetFlagByName("motion_blur")) == bots::MotionBlurMode::kOff) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXLOG_INFO("motion blur off (game amount {}, max velocity {})", ctx.f1.f64, ctx.f2.f64);
    }
    ctx.f1.f64 = 0.0;  // MotionBlurAmount
    ctx.f2.f64 = 0.0;  // MaxVelocity
  }
  __imp__sub_82D7DDD0(ctx, base);
}
