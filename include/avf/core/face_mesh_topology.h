// face_mesh_topology - the fixed MediaPipe face-mesh connectivity, embedded as
// pure data (ADR-0049). Indices address a Landmark Set (468-point base mesh).
// `face_mesh_contours()` is the lips + eyes + eyebrows + face-oval connection
// set a landmark visualization draws (MediaPipe FACEMESH_CONTOURS). The full
// tessellation is added when mesh-warp Face Effects need it.
//
// Connection data © The MediaPipe Authors, Apache-2.0 (from
// mediapipe/python/solutions/face_mesh_connections.py).
#pragma once

#include <vector>

namespace avf {

// One undirected connection between two landmarks, by index.
struct FaceEdge {
    int a = 0;
    int b = 0;
};

// The face-mesh contour connections (lips, both eyes, both eyebrows, face
// oval). Stable across the process.
const std::vector<FaceEdge>& face_mesh_contours();

// The full face-mesh tessellation (MediaPipe FACEMESH_TESSELLATION): every
// triangle edge over the 468-point base mesh, deduplicated as undirected
// connections. This is the dense "fish-net" the debug overlay draws.
const std::vector<FaceEdge>& face_mesh_tessellation();

}  // namespace avf