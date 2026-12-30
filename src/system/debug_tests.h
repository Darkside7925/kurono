// debug_tests.h: the tests of Debug Mode (apps/debug_mode.cpp). a test is a small text file, DEBUG/NAME.TXT on the
// KURONO partition or /home/user/Debug/NAME.TXT, so nobody has to rebuild the system to ask for one. how to write
// one: tools/debugmode/README.md. disk, commands and results run on an own worker, never on the gui.
#pragma once
#include <stdint.h>

namespace DebugTests {

enum Kind : uint8_t { K_DO, K_SAY, K_WAIT, K_OPEN, K_RUN, K_SCENE, K_ASK, K_RATE, K_WRITE };
enum Verdict : uint8_t { V_NONE, V_PASS, V_FAIL, V_DONE, V_STOPPED };   // DONE: no rule in the file to judge by

const int MAX_TESTS = 48, MAX_STEPS = 24, MAX_RULES = 6;

struct Step {
    Kind kind;
    char text[200];
    int  secs;                 // do, wait, scene: how long. 0 with do: until Done is pressed
    char opts[5][28];
    int  nopts;
};
struct Test {
    char file[24];             // NAME.TXT
    bool home;                 // from /home/user/Debug
    char title[72], by[28], why[240], group[24];
    int  secs;                 // the author's estimate, or the sum of the steps
    Step steps[MAX_STEPS];
    int  nsteps;
    char watch[MAX_RULES][32]; int nwatch;      // log lines to keep
    char need[MAX_RULES][72];  int nneed;       // the log must have a line with this
    char bad[MAX_RULES][72];   int nbad;        // and none with this
    char problem[96];          // why the file cannot run, empty when fine
    Verdict last;              // this session
    char last_file[16];
};

void Load();                   // read the folders again, on the worker
bool Loading();
int  Count();
const Test* Get(int i);

bool Start(int i);             // begins to record. false while the worker is busy
void StepBegin(int s);
void Answer(int s, const char* text);          // ask, rate, write, or "skipped"
bool RunCommand(int s);        // K_RUN on the worker; asks for approval like the terminal does
bool Scene(int s);             // K_SCENE, false when there is no such scene. gui thread
bool SceneRunning();
void Finish(bool stopped);     // judge and save, on the worker
bool Busy();                   // a command or the save is still going

struct Result { Verdict v; char file[16]; char why[120]; int lines; int secs; bool saved; };
const Result& Last();

}  // namespace DebugTests
