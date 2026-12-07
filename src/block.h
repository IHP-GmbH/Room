#pragma once

#include "instance.h"
#include "net.h"
#include "shape.h"
#include "types.h"

#include <cstdint>
#include <vector>

namespace room {

/*!****************************************************************************************
 * \brief The Block class holds flat view topology: shapes, instances, nets, and a cached bbox.
 *
 * Blocks are owned by CellContent and serialized either directly (verbose) or via CompactBlock.
 *****************************************************************************************/
class Block {
public:
    std::vector<Shape> &                                shapes() { return m_shapes; }
    const std::vector<Shape> &                          shapes() const { return m_shapes; }

    std::vector<Instance> &                             instances() { return m_instances; }
    const std::vector<Instance> &                       instances() const { return m_instances; }

    std::vector<Net> &                                  nets() { return m_nets; }
    const std::vector<Net> &                            nets() const { return m_nets; }

    const Box &                                         bbox() const { return m_bbox; }
    void                                                recomputeBBox();

    static Box                                          computeBBox(const Block &block);

    /// Largest object id ever given in this block, deleted objects included; see object_ids.h.
    std::uint64_t                                       highestId() const { return m_highestId; }
    void                                                setHighestId(std::uint64_t id) { m_highestId = id; }

private:
    std::vector<Shape>                                  m_shapes;
    std::vector<Instance>                               m_instances;
    std::vector<Net>                                    m_nets;
    Box                                                 m_bbox;
    std::uint64_t                                       m_highestId = 0;
};

} // namespace room
