#pragma once

namespace roadscript::cli {
    // `version`, `doctor` and `config show`. Each returns the exit status.
    int runVersion(bool jsonMode);
    // Checks that this build can read and write images and recover a watermark it embeds. Works entirely in memory:
    // no files, no network, nothing about the machine beyond the versions of the libraries in use.
    int runDoctor(bool jsonMode);
    int runConfigShow(bool jsonMode);
} // namespace roadscript::cli
