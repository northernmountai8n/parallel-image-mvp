#pragma once

#include <chrono>

void serve_http(const char* image, int port, std::chrono::milliseconds delay);
