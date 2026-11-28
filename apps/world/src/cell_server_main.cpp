// cellServer - standalone process boundary for the cell execution side (L104 first-slice close out).
//
// Unlike the world's manager role, this target does not compile the WorldApp management shell:
// only execution-side sources (cell_main entry + cell_app kernel + m1_link_server +
// cell_register_client + protocol codec). The process no longer carries world management,
// registration, topology, or capacity responsibility code. The simulation loop, WorldHost/Scene/
// Avatar, AOI, combat, and Lua are all assembled by the CellApp kernel (see run_cell_entry in
// cell_main.cpp). World no longer keeps the --role=cell delegation (L104 close out slice 1);
// cellServer is the sole execution-side entry point.
#include "world_app/cell_main.hpp"

int main(int argc, char* argv[]) {
    return world_app::run_cell_entry(argc, argv);
}
