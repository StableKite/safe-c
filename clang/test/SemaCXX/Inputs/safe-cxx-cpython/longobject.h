#pragma once
typedef struct _object PyObject;
extern "C" PyObject *PyLong_FromLong(long);
extern "C" PyObject *PyLong_FromLongLong(long long);
extern "C" PyObject *PyLong_FromUnsignedLongLong(unsigned long long);
