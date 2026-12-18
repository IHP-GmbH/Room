#pragma once

#include "database.h"

#include <string>
#include <vector>

namespace room {

/*!****************************************************************************************
 * \brief The GdsImporter class reads GDSII layout files into a ROOM Database.
 *****************************************************************************************/
class GdsImporter {
public:
    /*! \brief Import options for library name and DBU scale. */
    struct Options {
        std::string libName = "gds_import";
        double defaultDbuPerMicron = 1000.0;
    };

    GdsImporter();
    explicit GdsImporter(const Options &options);

    Database                                            importFile(const std::string &gdsPath) const;

    const std::vector<std::string> &                    warnings() const { return m_warnings; }
    const std::vector<std::string> &                    errors() const { return m_errors; }

    /*! True when a TEXT has rotation, KLayout MAG size, WIDTH, or PRESENTATION.
     *  OASIS TEXT cannot keep those fields, so GDS→OAS→ROOM must be skipped. */
    static bool                                         hasAnnotatedTexts(const std::string &gdsPath);

private:
    Options                                             m_options;
    mutable std::vector<std::string>                    m_warnings;
    mutable std::vector<std::string>                    m_errors;
};

} // namespace room
