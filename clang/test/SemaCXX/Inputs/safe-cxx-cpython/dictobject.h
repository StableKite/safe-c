#ifndef SAFE_CXX_TEST_DICTOBJECT_H
#define SAFE_CXX_TEST_DICTOBJECT_H

#include "longobject.h"

extern "C" int PyDict_GetItemRef(PyObject *, PyObject *, PyObject **);
extern "C" int PyDict_SetDefaultRef(PyObject *, PyObject *, PyObject *, PyObject **);

#endif
