// The dynamic state delta (dynamic_state.hpp).
#include "dynamic_state.hpp"

namespace nx::render::detail {

namespace {

template <class T>
bool differs(const T& a, const T& b) {
    return std::memcmp(&a, &b, sizeof a) != 0;
}

}  // namespace

uint32_t DynamicStates::apply(VkCommandBuffer cmd, const DynamicValues& v) {
    const bool all = !valid_;
    const DynamicValues& o = last_;
    uint32_t n = 0;
    auto changed = [&](const auto& a, const auto& b) {
        if (all || differs(a, b)) return ++n, true;
        return false;
    };
    if (changed(v.viewport, o.viewport)) vkCmdSetViewport(cmd, 0, 1, &v.viewport);
    if (changed(v.scissor, o.scissor)) vkCmdSetScissor(cmd, 0, 1, &v.scissor);
    if (changed(v.line_width, o.line_width)) vkCmdSetLineWidth(cmd, v.line_width);
    if (all || differs(v.bias_constant, o.bias_constant) || differs(v.bias_clamp, o.bias_clamp) ||
        differs(v.bias_slope, o.bias_slope))
        ++n, vkCmdSetDepthBias(cmd, v.bias_constant, v.bias_clamp, v.bias_slope);
    if (changed(v.blend_constants, o.blend_constants)) vkCmdSetBlendConstants(cmd, v.blend_constants);
    static constexpr VkStencilFaceFlags kFace[2] = {VK_STENCIL_FACE_FRONT_BIT, VK_STENCIL_FACE_BACK_BIT};
    for (int f = 0; f < 2; ++f) {
        if (changed(v.compare_mask[f], o.compare_mask[f])) vkCmdSetStencilCompareMask(cmd, kFace[f], v.compare_mask[f]);
        if (changed(v.write_mask[f], o.write_mask[f])) vkCmdSetStencilWriteMask(cmd, kFace[f], v.write_mask[f]);
        if (changed(v.reference[f], o.reference[f])) vkCmdSetStencilReference(cmd, kFace[f], v.reference[f]);
    }
    if (changed(v.cull, o.cull)) vkCmdSetCullMode(cmd, VkCullModeFlags(v.cull));
    if (changed(v.front_face, o.front_face)) vkCmdSetFrontFace(cmd, VkFrontFace(v.front_face));
    if (changed(v.topology, o.topology)) vkCmdSetPrimitiveTopology(cmd, VkPrimitiveTopology(v.topology));
    if (changed(v.depth_test, o.depth_test)) vkCmdSetDepthTestEnable(cmd, v.depth_test);
    if (changed(v.depth_write, o.depth_write)) vkCmdSetDepthWriteEnable(cmd, v.depth_write);
    if (changed(v.depth_compare, o.depth_compare)) vkCmdSetDepthCompareOp(cmd, VkCompareOp(v.depth_compare));
    if (changed(v.bounds_test, o.bounds_test)) vkCmdSetDepthBoundsTestEnable(cmd, v.bounds_test);
    if (changed(v.stencil_test, o.stencil_test)) vkCmdSetStencilTestEnable(cmd, v.stencil_test);
    for (int f = 0; f < 2; ++f)
        if (changed(v.stencil_op[f], o.stencil_op[f]))
            vkCmdSetStencilOp(cmd, kFace[f], VkStencilOp(v.stencil_op[f][0]), VkStencilOp(v.stencil_op[f][1]),
                              VkStencilOp(v.stencil_op[f][2]), VkCompareOp(v.stencil_op[f][3]));
    if (changed(v.bias_enable, o.bias_enable)) vkCmdSetDepthBiasEnable(cmd, v.bias_enable);
    if (changed(v.discard, o.discard)) vkCmdSetRasterizerDiscardEnable(cmd, v.discard);
    if (changed(v.restart, o.restart)) vkCmdSetPrimitiveRestartEnable(cmd, v.restart);
    last_ = v;
    valid_ = true;
    recorded_ += n;
    skipped_ += kCommands - n;
    return n;
}

}  // namespace nx::render::detail
