#pragma once
// Building JavaScript objects and arrays from C++ under bronze's moving GC.

#include "embed/embed.h"
#include "embed/embed_object_builder.h"

#include <cstdint>
#include <string>

namespace broremote::api {

namespace ev = bronze::embed;
using Value = bronze::Value;
using ObjectBuilder = bronze::embed::ObjectBuilder;

struct ArrayBuilder {
    ev::Persistent arr;
    uint32_t length = 0;

    ArrayBuilder() : arr(ev::makeArray(0)) {}

    void push(Value v) {
        ev::Persistent valP(v);
        arr.set(ev::setElement(arr.get(), length++, valP.get()));
    }
    void push(const std::string& s) { push(ev::fromUtf8(s)); }

    Value get() const { return arr.get(); }
};

}  // namespace broremote::api
