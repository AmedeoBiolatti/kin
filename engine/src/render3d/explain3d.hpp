#pragma once
// What a render of a scene into a view would leave out of what they ask for (Renderer3D::inactive): the options'
// dependencies on each other and on the device, in one place. No GPU, no allocation.
#include <kin/render3d/backend3d.hpp>
#include <kin/render3d/scene3d.hpp>
#include <kin/render3d/stats3d.hpp>

namespace kin {

const char* feature_name3d(Feature3D feature);

// `hdr_output`: the 2D pipeline the view is drawn into is a float one, which tonemaps itself.
void explain3d(const Scene3D& scene, const ViewOptions3D& view, const RendererCapabilities3D& can, bool hdr_output,
               FeatureNotes3D& out);

} // namespace kin
