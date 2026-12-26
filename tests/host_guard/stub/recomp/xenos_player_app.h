// Stand-in for the player's application: tests/xenos_host_test.py covers it.
#pragma once

#include <rex/app/title_app.h>

namespace n3::recomp {

template <typename Base>
class XenosPlayerApp : public Base {
 public:
  using Base::Base;
};

}  // namespace n3::recomp
