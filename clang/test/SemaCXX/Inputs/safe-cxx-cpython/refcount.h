#pragma once
#include "longobject.h"
extern "C" PyObject *Py_XNewRef(PyObject *);
extern "C" PyObject *Py_NewRef(PyObject *);
extern "C" void Py_DecRef(PyObject *);
extern "C" void Py_XDECREF(PyObject *);
