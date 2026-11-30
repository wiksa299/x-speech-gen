#pragma once

#include "process.hpp"

namespace xspeak {

// One worker serializes changes to a path. Queued changes to the same path coalesce.
class PreferenceWriter {
public:
    using Revision = std::uint64_t;
    using Completion = std::function<void(bool)>;
    struct Result { Revision revision; bool saved; };

    PreferenceWriter();
    ~PreferenceWriter();
    Revision write(fs::path path, Json value, Completion complete = {}, std::size_t limit = 0);
    void erase(fs::path path, Completion complete = {});
    Result result(const fs::path& path) const;
    void flush();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
