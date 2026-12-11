#pragma once
namespace spinel::shot {
// Select pixels from an already captured desktop. Never captures the live
// display after acquiring focus. Exit 0: saved, 2: canceled, 1: failed.
int select_frozen_area(const char *input, const char *output);
}
