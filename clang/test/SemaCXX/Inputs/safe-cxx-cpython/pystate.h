#pragma once
typedef struct _ts PyThreadState;
extern "C" PyThreadState *PyThreadState_Get(void);
