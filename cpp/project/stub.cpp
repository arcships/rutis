// Match FTLC's threaded runtime when compiling the dev host without its compiler TU.
#include <thread>
extern "C" void rutis_project_start() { std::thread([]{}).join(); }
extern "C" void rutis_project_tick() {}
// Keep the same throwing call boundaries as the embedded controller.
// These stubs are compiled for analysis only, never called by the host.
extern "C" bool rutis_project_command(const char* line, size_t size) {
    if (!line) throw std::runtime_error("missing command");
    return size && line[0]=='@';
}
extern "C" int rutis_project_input(char* bytes,unsigned capacity) {
    if (!bytes) throw std::runtime_error("missing input");
    return capacity ? -2 : 0;
}
