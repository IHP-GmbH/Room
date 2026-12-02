#pragma once

#include "term.h"
#include "types.h"

#include <string>
#include <cstdint>
#include <vector>

namespace room {

/*!****************************************************************************************
 * \brief The Net class represents a connectivity net with a signal type and terminal list.
 *****************************************************************************************/
class Net {
public:
    explicit Net(std::string name, SigType sigType = SigType::Signal);

    const std::string &                                 name() const { return m_name; }
    void                                                setName(std::string name) { m_name = std::move(name); }
    SigType                                             sigType() const { return m_sigType; }
    void                                                setSigType(SigType type) { m_sigType = type; }

    std::vector<Term> &                                 terms() { return m_terms; }
    const std::vector<Term> &                           terms() const { return m_terms; }

    /// Object id, unique per block across shapes, instances and nets; 0 = unassigned (object_ids.h).
    std::uint64_t                                       id() const { return m_id; }
    void                                                setId(std::uint64_t id) { m_id = id; }

private:
    std::string                                         m_name;
    SigType                                             m_sigType;
    std::vector<Term>                                   m_terms;
    std::uint64_t                                       m_id = 0;
};

} // namespace room
