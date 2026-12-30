#pragma once
//  see guard_test.cpp. both return a message, or null for a name they do not know.
namespace GuardTest {
const char* Panic(const char* how);   // rbp, rsp, irq, lock, two: normally does not come back
const char* Run(const char* what);    // diskclose
}
// end of file.
