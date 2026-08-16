// Scaffold stub: proves the toolchain compiles and links ImGui, GLFW and
// libmpv. Replaced by the spike (see CLAUDE.md, "Spike").
#include <cstdio>

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <mpv/client.h>

int main() {
    std::printf("imgui %s, glfw %s, libmpv api %lu.%lu\n", IMGUI_VERSION,
                glfwGetVersionString(), mpv_client_api_version() >> 16,
                mpv_client_api_version() & 0xffff);
    return 0;
}
