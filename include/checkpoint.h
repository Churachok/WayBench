#ifndef WB_CHECKPOINT_H
#define WB_CHECKPOINT_H
#include "collector.h"

int checkpoint_plan(const char *root, const struct options *, const struct inventory *, bool resume);
int checkpoint_prepare(const char *dir, bool resume);
int checkpoint_commit(const char *dir, const char *result);

#endif
