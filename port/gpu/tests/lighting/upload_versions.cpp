// SPDX-License-Identifier: GPL-2.0-or-later
#include "scene_replay/upload_versions.h"
#include <cassert>
#include <array>
int main() {
    using namespace replay;
    using namespace replay::uploads;
    std::array<u8,94208> data{};
    const auto sample=Publish(19,data.data(),data.size());
    assert(sample.serial && sample.published.valid());
    const Slot slot{22,40,data.size()};
    assert(!Lookup(slot,19).serial);
    Record(slot,sample,data.data());
    assert(Lookup(slot,19).recorded==sample.published);
    assert(!Lookup({21,40,data.size()},19).serial);
    assert(!Lookup({22,41,data.size()},19).serial);
    assert(!Lookup(slot,18).serial);
    assert(!Publish(19,nullptr,data.size()).serial);
    assert(!Publish(19,data.data(),4).serial);
    auto next=Publish(19,data.data(),data.size());
    data.back()=1;
    Record(slot,next,data.data());
    auto changed=Lookup(slot,19);
    assert(changed.serial>sample.serial && changed.recorded!=sample.published);
    auto shortUpload=Publish(20,data.data(),16384);
    Record({22,40,16384},shortUpload,data.data());
    assert(Lookup({22,40,16384},20).serial==shortUpload.serial);
    assert(Lookup(slot,19).serial==next.serial);
}
