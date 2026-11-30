#pragma once

#include "process.hpp"

namespace xspeak {

class FolderPicker {
public:
    struct Selection {
        std::string path;
        std::string error;
    };

    explicit FolderPicker(fs::path executable);
    ~FolderPicker();
    bool open(Json strings);
    bool pending() const;
    std::optional<Selection> take();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
