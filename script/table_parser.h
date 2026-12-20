#pragma once

#include "../common/mem_backend.h"
#include "../engine/freezer.h"
#include "../engine/scanner.h"

#include <cstdint>
#include <string>
#include <vector>

namespace kmem {

struct CtImportSummary {
    int imported = 0;
    int skipped_scripts = 0;
    int unresolved = 0;
};

class TableParser {
public:
    static bool export_ct(const std::string &path, const std::vector<SavedItem> &items, std::string &err_out);
    static CtImportSummary import_ct(const std::string &path, MemBackend &backend, FreezerEngine &freezer, std::string &err_out);

    static bool run_macro_file(const std::string &path, MemBackend &backend, ScannerEngine &scanner,
                               FreezerEngine &freezer, std::vector<std::string> &logs_out);
};

} // namespace kmem
