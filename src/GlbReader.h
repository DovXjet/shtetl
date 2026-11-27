#pragma once

#include "CompactMesh.h"

#include <QString>

#include <memory>

// A static glTF binary (.glb) read as a list of triangles for the compact mesh,
// with the hierarchy of its default scene as parts. The triangles are not
// unpacked: every mesh node of the scene is an instance (a mesh and the matrix
// it is placed with), and triangle(i) reads the shared vertex data from the
// file and transforms it on the way, so a file that places one mesh thousands
// of times costs nothing but the instance list.
class GlbScene
{
public:
  struct Primitive
  {
    const unsigned char* positions = nullptr; // float x, y, z
    size_t stride = 12;
    const unsigned char* indices = nullptr; // null: the vertices are the triangles
    int indexSize = 0; // 1, 2 or 4 bytes
    uint32_t triangles = 0;
  };
  struct Instance
  {
    Primitive primitive;
    double matrix[12]; // rows of the upper 3x4 part
    bool flip = false; // the matrix mirrors: swap two corners to keep the winding
  };

  size_t triangleCount() const { return m_TriangleCount; }
  // The three corners of triangle i, in the coordinates of the scene.
  void triangle(size_t i, vsg::vec3* p) const;
  // Per triangle as CompactSource::colors, empty when no material gave a color.
  const std::vector<uint32_t>& triangleColors() const { return m_TriangleColors; }
  const std::vector<PartNode>& parts() const { return m_Parts; }

  // Filled by readGlbScene.
  QByteArray m_Bytes;
  std::unique_ptr<class QFile> m_File; // keeps the mapping alive
  std::vector<Instance> m_Instances;
  std::vector<uint32_t> m_Firsts; // of each instance's first triangle
  size_t m_TriangleCount = 0;
  std::vector<uint32_t> m_TriangleColors;
  std::vector<PartNode> m_Parts;
};

// Reads the file, or returns null when it is not something the compact mesh can
// show (not a .glb, or with animations, skins, textures, extensions, cameras,
// ...): the caller then uses the generic scene graph path. The reason is
// logged. May throw "Abort requested!" when *cancel turns true.
std::unique_ptr<GlbScene> readGlbScene(const QString& path, const std::atomic<bool>* cancel);
