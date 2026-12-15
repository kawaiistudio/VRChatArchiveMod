#pragma once
#include <cstdint>
#include <string>
#include <vector>

// UDON CODE, READ BACK FROM THE LIVE PROGRAM (3.9.647, the F7 explorer's ANALYSE: "les scripts du world, je veux
// pouvoir tout debugger").
//
// An UdonBehaviour's program is plain data on this build, every name intact: _program -> UdonProgram with its
// ByteCode (big-endian uint32 words: NOP 0, PUSH 1, POP 2, JUMP_IF_FALSE 4, JUMP 5, EXTERN 6, ANNOTATION 7,
// JUMP_INDIRECT 8, COPY 9; every op but NOP/POP/COPY carries one operand), its Heap (UdonHeap._heap, one
// StrongBox<T> per address), its SymbolTable (address -> variable name) and its EntryPoints (event -> address).
// An EXTERN's operand is a heap slot holding the extern's signature, as a string or, once it ran, a
// CachedUdonExternDelegate with the signature kept in externSignature.
//
// The listing folds the PUSHes into what consumes them, the way the compiler emitted them:
//   PUSH a, PUSH b, COPY                        ->  b = a
//   PUSH x..., EXTERN "T.__M__Args__Ret"        ->  result = T.M(x...)
//   PUSH c, JUMP_IF_FALSE L                     ->  if not c goto L
// with the entry points and jump targets as labels, and constants shown by their value. Game thread only.
namespace VRCA::UdonDisasm {

    struct Line {
        uint32_t addr = 0;
        std::string text;
        enum Kind : uint8_t { Code, Entry, Label, Flow, Call, Copy } kind = Code;
    };

    struct Program {
        std::string name;              // the UdonSharp class when the program says it, else ""
        std::vector<Line> lines;       // the readable listing
        std::vector<Line> raw;         // one line per instruction, operands named
        std::vector<std::pair<std::string, uint32_t>> entries;   // event -> address, in address order
        int instructions = 0, bytes = 0, heap = 0, symbols = 0, externs = 0;
        std::string error;             // why the program could not be read, "" when it was
    };

    // Reads and disassembles the behaviour's program. False (with p.error) when there is nothing to read.
    bool Read(void* udonBehaviour, Program& p);

    // The listing as text: the readable lines, then the raw instructions.
    [[nodiscard]] std::string Text(Program const& p, void* udonBehaviour);
}
