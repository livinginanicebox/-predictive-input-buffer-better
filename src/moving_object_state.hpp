#pragma once

#include "moving_object_policy.hpp"
#include <tuple>
#include <type_traits>
#include <utility>

// Temporary geometry is a transaction, including GD's collision caches and the
// previous-position used by moving-platform physics. Engine objects/actions and
// section membership are never copied or advanced. Instantiable with test types.
namespace moving_object_state {
    template <typename Box> struct BoxState {
        decltype(std::declval<Box>().m_corners) corners;
        decltype(std::declval<Box>().m_positions) positions;
        decltype(std::declval<Box>().m_edges) edges;
        decltype(std::declval<Box>().m_projections) projections;
        decltype(std::declval<Box>().m_center) center;
        explicit BoxState(Box const& box) : corners(box.m_corners), positions(box.m_positions), edges(box.m_edges),
            projections(box.m_projections), center(box.m_center) {}
        void restore(Box& box) const {
            box.m_corners = corners; box.m_positions = positions; box.m_edges = edges;
            box.m_projections = projections; box.m_center = center;
        }
    };

    template <typename Object> class Geometry {
        using Point = std::remove_cvref_t<decltype(std::declval<Object>().getPosition())>;
        using Box = std::remove_pointer_t<decltype(std::declval<Object>().m_orientedBox)>;
        template <typename... T> static auto copy(std::tuple<T&...> const& tuple) { return std::tuple<T...>(tuple); }
        static auto fields(Object& o) {
            return std::tie(o.m_positionX, o.m_positionY, o.m_obPosition, o.m_lastPosition, o.m_objectRect, o.m_textureRect,
                o.m_positionXOffset, o.m_positionYOffset, o.m_rotationXOffset, o.m_rotationYOffset, o.m_unk2A8, o.m_unk2B0,
                o.m_unmodifiedPositionX, o.m_unmodifiedPositionY, o.m_startPosition, o.m_startRotationX, o.m_startRotationY,
                o.m_isDirty, o.m_isObjectPosDirty, o.m_isUnmodifiedPosDirty, o.m_isObjectRectDirty, o.m_isOrientedBoxDirty,
                o.m_isDisabled, o.m_isRotationAligned, o.m_shouldUseOuterOb, o.m_boxOffsetCalculated, o.m_boxOffset,
                o.m_isGroupDisabled, o.m_isGroupDisabledTemp, o.m_enabledGroupsCounter);
        }
        using Values = decltype(copy(fields(std::declval<Object&>())));
        Point nodePosition;
        moving_object_policy::Pose base;
        Values saved;
        Box* box;
        std::optional<BoxState<Box>> boxState;
    public:
        explicit Geometry(Object& o) : nodePosition(o.getPosition()),
            base{{o.m_positionX, o.m_positionY}, o.getRotationX(), o.getRotationY()}, saved(copy(fields(o))), box(o.m_orientedBox) {
            if (box) boxState.emplace(*box);
        }
        moving_object_policy::Pose const& pose() const { return base; }
        void place(Object& o, moving_object_policy::Pose p, moving_object_policy::Vec previous, bool disabled, int enabledCounter) const {
            auto d = p.position - base.position;
            o.setPosition(Point{static_cast<float>(nodePosition.x + d.x), static_cast<float>(nodePosition.y + d.y)});
            o.m_positionX = p.position.x; o.m_positionY = p.position.y;
            o.setRotationX(static_cast<float>(p.rotationX)); o.setRotationY(static_cast<float>(p.rotationY));
            o.m_lastPosition = Point{static_cast<float>(previous.x), static_cast<float>(previous.y)};
            o.m_enabledGroupsCounter = enabledCounter; o.m_isGroupDisabled = disabled;
            o.m_isObjectRectDirty = o.m_isOrientedBoxDirty = true;
            o.m_isObjectPosDirty = o.m_isUnmodifiedPosDirty = true;
        }
        void restore(Object& o) const {
            o.setPosition(nodePosition);
            o.setRotationX(static_cast<float>(base.rotationX)); o.setRotationY(static_cast<float>(base.rotationY));
            fields(o) = saved;
            if (box && boxState) boxState->restore(*box);
        }
    };
}
