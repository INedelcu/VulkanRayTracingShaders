#pragma once

#include "Geometry.h"

// A Wavefront .obj from the meshes folder next to the executable. Reads positions, texture coordinates and normals,
// and skips the rest, materials included. Faces of any corner count are triangulated as a fan; corners sharing a
// position but not a normal or uv become separate vertices, which is what a hard edge or a seam needs. Normals are
// computed from the faces when the file has none. Empty when the file can't be read.
MeshData LoadObjMesh(const char* name);
