// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <maya/MDagPath.h>
#include <maya/MFnDependencyNode.h>
#include <maya/MMatrix.h>
#include <maya/MObjectHandle.h>
#include <maya/MPlug.h>
#include <maya/MSelectionList.h>
#include <QtCore/QCoreApplication>
#include <QtCore/QThread>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

static_assert(sizeof(void*) == 8 && sizeof(double) == 8 && sizeof(float) == 4);
static_assert(std::numeric_limits<double>::is_iec559 && std::numeric_limits<float>::is_iec559);
static_assert(PY_MAJOR_VERSION == 3 && PY_MINOR_VERSION == 10);
static_assert(MAYA_API_VERSION / 10000 == 2024);
#if !defined(_WIN64) || !defined(_M_X64)
#error This sampler targets Win64 Maya 2024.
#endif

namespace
{
constexpr int SamplerAbi = 1;
constexpr Py_ssize_t MatrixBytes = 16 * sizeof(double);
constexpr char PoseType[] = "mtou_livelink.pose";
constexpr char VisibilityType[] = "mtou_livelink.visibility";
using OwnedPy = std::unique_ptr<PyObject, decltype(&Py_DecRef)>;

struct Bone
{
    MDagPath path;
    MObjectHandle node;
};

struct CurvePlug
{
    MPlug plug;
    MObjectHandle node;
    std::string name;
};

struct Curve
{
    std::string name;
    std::vector<CurvePlug> plugs;
};

struct Pose
{
    std::vector<Bone> bones;
    std::vector<Curve> curves;
    double curveTolerance;
};

struct VisibilityNode
{
    MObjectHandle node;
    MPlug visible;
    MPlug lod;
    MPlug overrideEnabled;
    MPlug overrideVisible;
    bool evaluated = false;
};

struct Mesh
{
    std::vector<size_t> ancestors;
    MPlug intermediate;
};

struct Visibility
{
    std::vector<VisibilityNode> nodes;
    std::vector<Mesh> meshes;
};

bool select(PyObject* name, MSelectionList& selection)
{
    const char* utf8 = PyUnicode_AsUTF8(name);
    if (!utf8)
        return false;
    MString mayaName;
    if (mayaName.setUTF8(utf8) && selection.add(mayaName) && selection.length() == 1)
        return true;
    PyErr_Format(PyExc_ValueError, "Maya input no longer resolves uniquely: %U", name);
    return false;
}

template <class T, const char* Name>
void destroy(PyObject* capsule)
{
    delete static_cast<T*>(PyCapsule_GetPointer(capsule, Name));
}

template <class T, const char* Name>
PyObject* own(std::unique_ptr<T> value)
{
    PyObject* capsule = PyCapsule_New(value.get(), Name, destroy<T, Name>);
    if (capsule)
        value.release();
    return capsule;
}

PyObject* bindPose(PyObject*, PyObject* args)
{
    PyObject *bonePaths, *curves;
    double curveTolerance;
    if (!PyArg_ParseTuple(args, "O!O!d", &PyTuple_Type, &bonePaths, &PyTuple_Type, &curves, &curveTolerance))
        return nullptr;

    auto pose = std::make_unique<Pose>();
    pose->curveTolerance = curveTolerance;
    pose->bones.reserve(PyTuple_GET_SIZE(bonePaths));
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(bonePaths); ++i)
    {
        PyObject* name = PyTuple_GET_ITEM(bonePaths, i);
        MSelectionList selection;
        MDagPath path;
        if (!select(name, selection))
            return nullptr;
        if (!selection.getDagPath(0, path))
            return PyErr_Format(PyExc_ValueError, "Cannot resolve the DAG instance for bone %U", name);
        pose->bones.push_back({path, MObjectHandle(path.node())});
    }

    pose->curves.reserve(PyTuple_GET_SIZE(curves));
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(curves); ++i)
    {
        PyObject* name;
        PyObject* inputs;
        if (!PyArg_ParseTuple(PyTuple_GET_ITEM(curves, i), "UO!", &name, &PyTuple_Type, &inputs))
            return nullptr;
        const char* curveName = PyUnicode_AsUTF8(name);
        if (!curveName)
            return nullptr;
        if (PyTuple_GET_SIZE(inputs) == 0)
            return PyErr_Format(PyExc_ValueError, "BlendShape alias %U has no weights", name);
        Curve curve{curveName};
        curve.plugs.reserve(PyTuple_GET_SIZE(inputs));
        for (Py_ssize_t j = 0; j < PyTuple_GET_SIZE(inputs); ++j)
        {
            PyObject* input = PyTuple_GET_ITEM(inputs, j);
            MSelectionList selection;
            MPlug plug;
            if (!select(input, selection))
                return nullptr;
            if (!selection.getPlug(0, plug))
                return PyErr_Format(PyExc_ValueError, "Cannot resolve BlendShape weight %U", input);
            curve.plugs.push_back({plug, MObjectHandle(plug.node()), PyUnicode_AsUTF8(input)});
        }
        pose->curves.push_back(std::move(curve));
    }
    return own<Pose, PoseType>(std::move(pose));
}

PyObject* curveConflict(const Curve& curve)
{
    std::ostringstream details;
    details.imbue(std::locale::classic());
    details << std::setprecision(std::numeric_limits<double>::max_digits10);
    for (size_t i = 0; i < curve.plugs.size(); ++i)
    {
        const CurvePlug& input = curve.plugs[i];
        details << (i ? ", " : "") << input.name << '=';
        if (input.node.isValid())
            details << input.plug.asDouble();
        else
            details << "<removed>";
    }
    return PyErr_Format(PyExc_ValueError, "conflicting values for BlendShape alias %s: %s",
                        curve.name.c_str(), details.str().c_str());
}

PyObject* sample(PyObject*, PyObject* capsule)
{
    const auto* pose = static_cast<const Pose*>(PyCapsule_GetPointer(capsule, PoseType));
    if (!pose)
        return nullptr;
    OwnedPy matrices(PyBytes_FromStringAndSize(nullptr, pose->bones.size() * MatrixBytes), Py_DecRef);
    OwnedPy curves(PyBytes_FromStringAndSize(nullptr, pose->curves.size() * sizeof(float)), Py_DecRef);
    if (!matrices || !curves)
        return nullptr;

    char* dst = PyBytes_AS_STRING(matrices.get());
    for (size_t i = 0; i < pose->bones.size(); ++i)
    {
        const Bone& bone = pose->bones[i];
        if (!bone.node.isValid() || !bone.path.isValid())
            return PyErr_Format(PyExc_ValueError, "Maya DAG instance for bone %zu is invalid", i);
        MStatus status;
        MMatrix matrix = bone.path.inclusiveMatrix(&status);
        if (!status)
            return PyErr_Format(PyExc_ValueError, "Cannot evaluate world matrix for bone %zu", i);
        for (const auto& row : matrix.matrix)
            for (double value : row)
                if (!std::isfinite(value))
                    return PyErr_Format(PyExc_FloatingPointError, "Non-finite world matrix for bone %zu", i);
        if (matrix[3][3] != 1)
            return PyErr_Format(PyExc_FloatingPointError, "Non-affine world matrix for bone %zu", i);
        if (matrix[0][3] != 0 || matrix[1][3] != 0 || matrix[2][3] != 0)
        {
            // Maya playback can leave double roundoff in the otherwise zero projective terms.
            constexpr double roundoff = std::numeric_limits<double>::epsilon();
            if (std::abs(matrix[0][3]) > roundoff || std::abs(matrix[1][3]) > roundoff ||
                std::abs(matrix[2][3]) > roundoff)
                return PyErr_Format(PyExc_FloatingPointError, "Non-affine world matrix for bone %zu", i);
            matrix[0][3] = matrix[1][3] = matrix[2][3] = 0;
        }
        std::memcpy(dst, matrix.matrix, MatrixBytes);
        dst += MatrixBytes;
    }

    dst = PyBytes_AS_STRING(curves.get());
    for (size_t i = 0; i < pose->curves.size(); ++i)
    {
        const Curve& curve = pose->curves[i];
        double reference = 0;
        for (size_t j = 0; j < curve.plugs.size(); ++j)
        {
            const CurvePlug& input = curve.plugs[j];
            MStatus status;
            if (!input.node.isValid())
                return PyErr_Format(PyExc_ValueError, "Maya input for curve %zu (%s) is invalid",
                                    i, input.name.c_str());
            const double value = input.plug.asDouble(&status);
            if (!status)
                return PyErr_Format(PyExc_ValueError, "Cannot evaluate curve %zu (%s)",
                                    i, input.name.c_str());
            if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
                return PyErr_Format(PyExc_FloatingPointError, "Curve %zu (%s) is outside the finite float range",
                                    i, curve.name.c_str());
            if (j == 0)
            {
                reference = value;
            }
            else if (std::abs(value - reference) > pose->curveTolerance)
            {
                return curveConflict(curve);
            }
        }
        const float value = static_cast<float>(reference);
        std::memcpy(dst, &value, sizeof(value));
        dst += sizeof(value);
    }
    return PyTuple_Pack(2, matrices.get(), curves.get());
}

PyObject* bindVisibility(PyObject*, PyObject* paths)
{
    if (!PyTuple_Check(paths))
        return PyErr_Format(PyExc_TypeError, "Expected a tuple of mesh instance paths");

    auto visibility = std::make_unique<Visibility>();
    visibility->meshes.reserve(PyTuple_GET_SIZE(paths));
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(paths); ++i)
    {
        PyObject* name = PyTuple_GET_ITEM(paths, i);
        MDagPath path;
        MSelectionList selection;
        if (!select(name, selection))
            return nullptr;
        if (!selection.getDagPath(0, path) || !path.hasFn(MFn::kMesh))
            return PyErr_Format(PyExc_ValueError, "Cannot resolve the DAG instance for mesh %U", name);
        Mesh mesh;
        mesh.intermediate = MFnDependencyNode(path.node()).findPlug("intermediateObject", false);
        while (path.length())
        {
            const MObject object = path.node();
            auto node = std::find_if(visibility->nodes.begin(), visibility->nodes.end(),
                [&object](const VisibilityNode& other) { return other.node == object; });
            mesh.ancestors.push_back(node - visibility->nodes.begin());
            if (node == visibility->nodes.end())
            {
                const MFnDependencyNode fn(object);
                visibility->nodes.push_back({MObjectHandle(object),
                    fn.findPlug("visibility", false), fn.findPlug("lodVisibility", false),
                    fn.findPlug("overrideEnabled", false), fn.findPlug("overrideVisibility", false)});
            }
            if (!path.pop())
                return PyErr_Format(PyExc_ValueError, "Cannot resolve ancestors for mesh %U", name);
        }
        visibility->meshes.push_back(std::move(mesh));
    }
    return own<Visibility, VisibilityType>(std::move(visibility));
}

bool readBool(const MPlug& plug, bool missingValue, bool& ok)
{
    if (plug.isNull())
        return missingValue;
    MStatus status;
    const bool value = plug.asBool(&status);
    ok = ok && status;
    return value;
}

PyObject* visibleMask(PyObject*, PyObject* capsule)
{
    auto* visibility = static_cast<Visibility*>(PyCapsule_GetPointer(capsule, VisibilityType));
    if (!visibility)
        return nullptr;
    for (size_t i = 0; i < visibility->nodes.size(); ++i)
    {
        auto& node = visibility->nodes[i];
        if (!node.node.isValid())
            return PyErr_Format(PyExc_ValueError, "Maya visibility input %zu is invalid", i);
        bool ok = true;
        node.evaluated = readBool(node.visible, true, ok) && readBool(node.lod, true, ok) &&
            (!readBool(node.overrideEnabled, false, ok) || readBool(node.overrideVisible, true, ok));
        if (!ok)
            return PyErr_Format(PyExc_ValueError, "Cannot evaluate Maya visibility input %zu", i);
    }
    PyObject* mask = PyBytes_FromStringAndSize(nullptr, visibility->meshes.size());
    if (!mask)
        return nullptr;
    for (size_t i = 0; i < visibility->meshes.size(); ++i)
    {
        const Mesh& mesh = visibility->meshes[i];
        bool ok = true;
        const bool intermediate = readBool(mesh.intermediate, false, ok);
        if (!ok)
        {
            Py_DECREF(mask);
            return PyErr_Format(PyExc_ValueError, "Cannot evaluate visibility for mesh %zu", i);
        }
        PyBytes_AS_STRING(mask)[i] = !intermediate &&
            std::all_of(mesh.ancestors.begin(), mesh.ancestors.end(),
                [visibility](size_t node) { return visibility->nodes[node].evaluated; });
    }
    return mask;
}

template <PyCFunction Function>
PyObject* invoke(PyObject* self, PyObject* args)
{
    // Maya owns the Qt application on the host thread, including in mayapy.
    const auto* application = QCoreApplication::instance();
    if (!application || application->thread() != QThread::currentThread())
        return PyErr_Format(PyExc_RuntimeError, "Maya sampling must stay on the Maya main thread");
    try
    {
        return Function(self, args);
    }
    catch (const std::bad_alloc&)
    {
        return PyErr_NoMemory();
    }
    catch (const std::exception& error)
    {
        return PyErr_Format(PyExc_RuntimeError, "Maya native sampler: %s", error.what());
    }
}

PyMethodDef Methods[] = {
    {"bind_pose", invoke<bindPose>, METH_VARARGS, "Freeze the ordered DAG paths and BlendShape weights."},
    {"sample", invoke<sample>, METH_O, "Read immutable world-matrix and curve bytes."},
    {"bind_visibility", invoke<bindVisibility>, METH_O, "Freeze visibility inputs for the mesh instances."},
    {"visible_mask", invoke<visibleMask>, METH_O, "Evaluate the visibility of each frozen mesh instance."},
    {nullptr}
};

PyModuleDef Module = {PyModuleDef_HEAD_INIT, "_maya_pose", nullptr, 0, Methods};
} // namespace

PyMODINIT_FUNC PyInit__maya_pose()
{
    OwnedPy module(PyModule_Create(&Module), Py_DecRef);
    if (!module || PyModule_AddIntConstant(module.get(), "ABI_VERSION", SamplerAbi) < 0 ||
        PyModule_AddIntConstant(module.get(), "MAYA_API_VERSION", MAYA_API_VERSION) < 0 ||
        PyModule_AddIntConstant(module.get(), "COMPILER_VERSION", _MSC_FULL_VER) < 0)
        return nullptr;
    return module.release();
}
