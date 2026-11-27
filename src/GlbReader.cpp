#include "GlbReader.h"

#include "Logging.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>

namespace
{
  struct Unsupported
  {
    std::string why;
  };

  struct GNode
  {
    QString name;
    int mesh = -1;
    std::vector<int> children;
    double matrix[16]; // column major, as glTF
  };

  uint32_t srgbByte(double linear)
  {
    const double c = std::clamp(linear, 0.0, 1.0);
    const double s = c <= 0.0031308 ? c * 12.92 : 1.055 * std::pow(c, 1.0 / 2.4) - 0.055;
    return uint32_t(std::lround(s * 255.0));
  }

  void multiply(const double* a, const double* b, double* out) // column major: out = a * b
  {
    for (int c = 0; c < 4; ++c)
      for (int r = 0; r < 4; ++r)
      {
        double sum = 0;
        for (int k = 0; k < 4; ++k) sum += a[k * 4 + r] * b[c * 4 + k];
        out[c * 4 + r] = sum;
      }
  }

  struct Builder
  {
    const QJsonObject& json;
    const uchar* bin;
    size_t binSize;
    GlbScene& scene;
    std::vector<GNode> nodes;
    std::map<std::pair<int, int>, int> primitiveCache; // not used for sharing of Primitive, see meshPrimitives
    std::map<int, std::vector<std::pair<GlbScene::Primitive, uint32_t>>> meshes; // per mesh: primitive and its color (0: none)
    bool anyColor = false;
    const std::atomic<bool>* cancel;

    QJsonObject at(const char* array, int index) const
    {
      const QJsonArray a = json.value(array).toArray();
      if (index < 0 || index >= a.size()) throw Unsupported{std::string("bad index into ") + array};
      return a[index].toObject();
    }

    const uchar* view(const QJsonObject& accessor, size_t elementSize, size_t& stride, int expectedType, const char* typeName)
    {
      if (accessor.contains("sparse")) throw Unsupported{"sparse accessor"};
      if (!accessor.contains("bufferView")) throw Unsupported{"accessor without a buffer view"};
      if (accessor.value("type").toString() != typeName) throw Unsupported{"unexpected accessor type"};
      if (accessor.value("componentType").toInt() != expectedType) throw Unsupported{"unexpected component type"};
      const QJsonObject bv = at("bufferViews", accessor.value("bufferView").toInt());
      if (bv.value("buffer").toInt() != 0) throw Unsupported{"more than one buffer"};
      stride = size_t(bv.value("byteStride").toInt(0));
      if (stride == 0) stride = elementSize;
      const size_t count = size_t(accessor.value("count").toDouble());
      const size_t offset = size_t(bv.value("byteOffset").toDouble(0)) + size_t(accessor.value("byteOffset").toDouble(0));
      if (count == 0 || offset + stride * (count - 1) + elementSize > binSize) throw Unsupported{"accessor outside the binary chunk"};
      return bin + offset;
    }

    const std::vector<std::pair<GlbScene::Primitive, uint32_t>>& meshPrimitives(int mesh)
    {
      auto found = meshes.find(mesh);
      if (found != meshes.end()) return found->second;
      auto& result = meshes[mesh];
      for (const QJsonValue& pv : at("meshes", mesh).value("primitives").toArray())
      {
        const QJsonObject p = pv.toObject();
        if (p.value("mode").toInt(4) != 4) throw Unsupported{"primitive that is not a triangle list"};
        if (p.contains("targets")) throw Unsupported{"morph targets"};
        const QJsonObject attributes = p.value("attributes").toObject();
        if (!attributes.contains("POSITION")) throw Unsupported{"primitive without positions"};
        const QJsonObject pa = at("accessors", attributes.value("POSITION").toInt());
        GlbScene::Primitive prim;
        prim.positions = view(pa, 12, prim.stride, 5126, "VEC3");
        const size_t vertexCount = size_t(pa.value("count").toDouble());
        if (p.contains("indices"))
        {
          const QJsonObject ia = at("accessors", p.value("indices").toInt());
          const int type = ia.value("componentType").toInt();
          prim.indexSize = type == 5121 ? 1 : type == 5123 ? 2 : 4;
          size_t stride;
          prim.indices = view(ia, size_t(prim.indexSize), stride, type, "SCALAR");
          if (stride != size_t(prim.indexSize)) throw Unsupported{"strided indices"};
          const size_t count = size_t(ia.value("count").toDouble());
          prim.triangles = uint32_t(count / 3);
          for (size_t k = 0; k < prim.triangles * 3; ++k)
          {
            uint32_t v = 0;
            std::memcpy(&v, prim.indices + k * size_t(prim.indexSize), size_t(prim.indexSize)); // little endian
            if (v >= vertexCount) throw Unsupported{"index out of range"};
          }
        }
        else
          prim.triangles = uint32_t(vertexCount / 3);

        uint32_t color = 0;
        if (p.contains("material"))
        {
          const QJsonObject material = at("materials", p.value("material").toInt());
          const QJsonObject pbr = material.value("pbrMetallicRoughness").toObject();
          double rgb[3] = {1, 1, 1};
          const QJsonArray f = pbr.value("baseColorFactor").toArray();
          if (f.size() >= 3)
            for (int k = 0; k < 3; ++k) rgb[k] = f[k].toDouble(1);
          // The opacity of a BLEND material goes into the top byte (1..254;
          // 255 is opaque), which the viewport draws as see-through triangles.
          uint32_t alpha = 255;
          if (pbr.contains("baseColorFactor") && material.value("alphaMode").toString() == "BLEND" && f.size() >= 4)
            alpha = std::clamp<uint32_t>(uint32_t(std::lround(std::clamp(f[3].toDouble(1), 0.0, 1.0) * 255.0)), 1, 255);
          color = (alpha << 24) | srgbByte(rgb[0]) | (srgbByte(rgb[1]) << 8) | (srgbByte(rgb[2]) << 16);
          anyColor = true;
        }
        if (prim.triangles) result.emplace_back(prim, color);
      }
      return result;
    }

    void addInstances(int mesh, const double* m)
    {
      const double det = m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) + m[8] * (m[1] * m[6] - m[5] * m[2]);
      for (const auto& [prim, color] : meshPrimitives(mesh))
      {
        if (scene.m_TriangleCount + prim.triangles > 0x7FFFFFFFu / 3) throw Unsupported{"too many triangles"};
        GlbScene::Instance inst;
        inst.primitive = prim;
        for (int r = 0; r < 3; ++r)
          for (int c = 0; c < 4; ++c) inst.matrix[r * 4 + c] = m[c * 4 + r];
        inst.flip = det < 0;
        scene.m_Instances.push_back(inst);
        scene.m_Firsts.push_back(uint32_t(scene.m_TriangleCount));
        scene.m_TriangleColors.resize(scene.m_TriangleCount + prim.triangles, color);
        scene.m_TriangleCount += prim.triangles;
      }
    }

    QString nameOf(int node) const { return nodes[size_t(node)].name.isEmpty() ? QString("Node %1").arg(node) : nodes[size_t(node)].name; }

    bool meshLeaf(int node) const { return nodes[size_t(node)].children.empty() && nodes[size_t(node)].mesh >= 0; }

    // Adds the node to the hierarchy under `parent`. A group whose children are
    // all mesh-only leaves, and are not named when the group isn't, becomes a
    // single part owning all of them: a file with 50000 instanced meshes must
    // not give 50000 rows.
    void addNode(int node, int parent, const double* parentMatrix, int depth, std::set<int>& path)
    {
      if (depth > 64 || !path.insert(node).second) throw Unsupported{"node hierarchy too deep or cyclic"};
      if ((scene.m_Parts.size() & 0xFF) == 0 && cancel && cancel->load()) throw std::runtime_error("Abort requested!");
      const GNode& n = nodes[size_t(node)];
      double m[16];
      multiply(parentMatrix, n.matrix, m);

      const int part = int(scene.m_Parts.size());
      const uint32_t first = uint32_t(scene.m_TriangleCount);
      scene.m_Parts.push_back({nameOf(node), parent, true, first, first});

      bool collapse = false;
      if (n.mesh < 0 && !n.children.empty())
      {
        const bool allLeaves = std::all_of(n.children.begin(), n.children.end(), [this](int c) { return meshLeaf(c); });
        const bool anyNamed = std::any_of(n.children.begin(), n.children.end(), [this](int c) { return !nodes[size_t(c)].name.isEmpty(); });
        collapse = allLeaves && (!anyNamed || !n.name.isEmpty());
      }

      if (collapse)
      {
        for (int c : n.children)
        {
          double cm[16];
          multiply(m, nodes[size_t(c)].matrix, cm);
          addInstances(nodes[size_t(c)].mesh, cm);
        }
      }
      else if (n.children.empty())
      {
        if (n.mesh >= 0) addInstances(n.mesh, m);
      }
      else
      {
        scene.m_Parts[size_t(part)].leaf = false;
        if (n.mesh >= 0)
        {
          addInstances(n.mesh, m);
          if (scene.m_TriangleCount > first) scene.m_Parts.push_back({nameOf(node) + " (mesh)", part, true, first, uint32_t(scene.m_TriangleCount)});
        }
        for (int c : n.children) addNode(c, part, m, depth + 1, path);
      }
      if (scene.m_Parts[size_t(part)].leaf) scene.m_Parts[size_t(part)].endTriangle = uint32_t(scene.m_TriangleCount);
      path.erase(node);
    }
  };

  void localMatrix(const QJsonObject& node, double* m)
  {
    for (int i = 0; i < 16; ++i) m[i] = (i % 5 == 0) ? 1.0 : 0.0;
    const QJsonArray matrix = node.value("matrix").toArray();
    if (matrix.size() == 16)
    {
      for (int i = 0; i < 16; ++i) m[i] = matrix[i].toDouble();
      return;
    }
    double t[3] = {0, 0, 0}, s[3] = {1, 1, 1}, q[4] = {0, 0, 0, 1};
    auto read = [&node](const char* key, double* v, int n) {
      const QJsonArray a = node.value(key).toArray();
      if (a.size() == n)
        for (int i = 0; i < n; ++i) v[i] = a[i].toDouble();
    };
    read("translation", t, 3);
    read("scale", s, 3);
    read("rotation", q, 4);
    const double len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (len > 0)
      for (double& v : q) v /= len;
    const double x = q[0], y = q[1], z = q[2], w = q[3];
    const double r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    for (int c = 0; c < 3; ++c)
      for (int row = 0; row < 3; ++row) m[c * 4 + row] = r[row][c] * s[c];
    for (int row = 0; row < 3; ++row) m[12 + row] = t[row];
  }
} // namespace

void GlbScene::triangle(size_t i, vsg::vec3* p) const
{
  const size_t k = size_t(std::upper_bound(m_Firsts.begin(), m_Firsts.end(), uint32_t(i)) - m_Firsts.begin()) - 1;
  const Instance& inst = m_Instances[k];
  const Primitive& prim = inst.primitive;
  const size_t local = i - m_Firsts[k];
  for (int c = 0; c < 3; ++c)
  {
    size_t vertex = local * 3 + size_t(c);
    if (prim.indices)
    {
      uint32_t v = 0;
      std::memcpy(&v, prim.indices + vertex * size_t(prim.indexSize), size_t(prim.indexSize));
      vertex = v;
    }
    float f[3];
    std::memcpy(f, prim.positions + vertex * prim.stride, sizeof f);
    const double* m = inst.matrix;
    const int slot = inst.flip && c > 0 ? 3 - c : c;
    p[slot] = vsg::vec3(float(m[0] * f[0] + m[1] * f[1] + m[2] * f[2] + m[3]), float(m[4] * f[0] + m[5] * f[1] + m[6] * f[2] + m[7]),
                        float(m[8] * f[0] + m[9] * f[1] + m[10] * f[2] + m[11]));
  }
}

std::unique_ptr<GlbScene> readGlbScene(const QString& path, const std::atomic<bool>* cancel)
{
  auto scene = std::unique_ptr<GlbScene>(new GlbScene);
  scene->m_File = std::make_unique<QFile>(path);
  QFile& file = *scene->m_File;
  if (!file.open(QIODevice::ReadOnly)) return nullptr;
  const qint64 size = file.size();
  const uchar* data = file.map(0, size);
  if (!data)
  {
    scene->m_Bytes = file.readAll();
    data = reinterpret_cast<const uchar*>(scene->m_Bytes.constData());
  }
  auto u32 = [data](qint64 offset) {
    uint32_t value;
    std::memcpy(&value, data + offset, sizeof value);
    return value;
  };
  constexpr uint32_t JsonChunk = 0x4E4F534A, BinChunk = 0x004E4942;
  if (size < 28 || u32(0) != 0x46546C67 || u32(16) != JsonChunk) return nullptr;
  const qint64 jsonLength = u32(12);
  if (20 + jsonLength > size) return nullptr;
  const uchar* bin = nullptr;
  size_t binSize = 0;
  const qint64 binHeader = 20 + jsonLength;
  if (binHeader + 8 <= size && u32(binHeader + 4) == BinChunk)
  {
    bin = data + binHeader + 8;
    binSize = size_t(std::min<qint64>(u32(binHeader), size - binHeader - 8));
  }
  const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromRawData(reinterpret_cast<const char*>(data) + 20, int(jsonLength)));
  if (!doc.isObject()) return nullptr;
  const QJsonObject json = doc.object();

  try
  {
    for (const char* key : {"animations", "skins", "cameras", "textures", "images", "extensionsUsed", "extensionsRequired"})
      if (!json.value(key).toArray().isEmpty()) throw Unsupported{std::string("it has ") + key};
    if (!bin) throw Unsupported{"no binary chunk"};
    const QJsonArray buffers = json.value("buffers").toArray();
    if (buffers.size() > 1 || (buffers.size() == 1 && buffers[0].toObject().contains("uri"))) throw Unsupported{"external or several buffers"};

    Builder b{json, bin, binSize, *scene, {}, {}, {}, false, cancel};
    for (const QJsonValue& v : json.value("nodes").toArray())
    {
      const QJsonObject o = v.toObject();
      if (o.contains("skin") || o.contains("camera") || o.contains("weights")) throw Unsupported{"skin, camera or morph weights on a node"};
      GNode n;
      n.name = o.value("name").toString();
      n.mesh = o.value("mesh").toInt(-1);
      for (const QJsonValue& c : o.value("children").toArray())
      {
        const int child = c.toInt(-1);
        if (child < 0 || child >= json.value("nodes").toArray().size()) throw Unsupported{"bad child index"};
        n.children.push_back(child);
      }
      localMatrix(o, n.matrix);
      b.nodes.push_back(std::move(n));
    }
    const QJsonArray scenes = json.value("scenes").toArray();
    if (scenes.isEmpty()) throw Unsupported{"no scene"};
    const int sceneIndex = json.contains("scene") ? json.value("scene").toInt() : 0;
    if (sceneIndex < 0 || sceneIndex >= scenes.size()) throw Unsupported{"bad default scene"};

    double identity[16];
    for (int i = 0; i < 16; ++i) identity[i] = (i % 5 == 0) ? 1.0 : 0.0;
    std::set<int> path;
    for (const QJsonValue& r : scenes[sceneIndex].toObject().value("nodes").toArray())
    {
      const int root = r.toInt(-1);
      if (root < 0 || size_t(root) >= b.nodes.size()) throw Unsupported{"bad root node"};
      b.addNode(root, -1, identity, 0, path);
    }
    if (scene->m_TriangleCount == 0) throw Unsupported{"no triangles"};
    if (!b.anyColor) scene->m_TriangleColors.clear();
  }
  catch (const Unsupported& u)
  {
    spdlog::info("readGlbScene: {} is read as a scene graph: {}", path.toStdString(), u.why);
    return nullptr;
  }
  pruneParts(scene->m_Parts);
  spdlog::info("readGlbScene: {} triangles in {} instances, {} part(s)", scene->m_TriangleCount, scene->m_Instances.size(), scene->m_Parts.size());
  return scene;
}
