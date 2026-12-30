// kurono.gltest=1: run a list of commands from the data volume inside the alpine layer and
// print what they say, for the gpu rigs (tools/gpu).
#pragma once
namespace GpuTest {
void BootInit(const char* cmdline);
bool Pending();
void Entry();
}
