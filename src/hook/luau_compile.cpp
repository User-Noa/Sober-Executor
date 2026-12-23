// luau_compile — source -> Luau bytecode, for rbxexec and the gates.
//
// Usage: luau_compile <in.lua> <out.luac> [--no-opt]
//
// The client's loader wants bytecode, so the front-end compiles here and the
// hook rewrites the opcode bytes to the client's numbering before loading.
#include <Luau/Compiler.h>

#include <cstdio>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <in.lua> <out.luac> [--no-opt]\n", argv[0]);
        return 2;
    }
    FILE* in = fopen(argv[1], "rb");
    if (!in) {
        perror(argv[1]);
        return 1;
    }
    std::string source;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) source.append(buf, n);
    fclose(in);

    Luau::CompileOptions opts;
    opts.debugLevel = 1;
    if (argc > 3 && strcmp(argv[3], "--no-opt") == 0) opts.optimizationLevel = 0;

    std::string bytecode = Luau::compile(source, opts);
    // Luau signals a compile failure with a string whose first byte is 0,
    // followed by the message. Writing it out would produce a "bytecode" file
    // that the loader then rejects with a confusing error, and build.sh would
    // copy it over a good shim.luac.
    if (bytecode.empty() || bytecode[0] == '\0') {
        fprintf(stderr, "%s\n", bytecode.empty() ? "compile failed" : bytecode.c_str() + 1);
        return 1;
    }
    FILE* out = fopen(argv[2], "wb");
    if (!out) {
        perror(argv[2]);
        return 1;
    }
    if (fwrite(bytecode.data(), 1, bytecode.size(), out) != bytecode.size()) {
        perror(argv[2]);
        fclose(out);
        return 1;
    }
    fclose(out);
    printf("%zu\n", bytecode.size());
    return 0;
}
