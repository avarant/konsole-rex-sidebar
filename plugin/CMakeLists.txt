# Built inside a Konsole source tree: build.sh links this folder in as src/plugins/RexSidebar.
kcoreaddons_add_plugin(konsole_rexsidebarplugin
SOURCES
    rexsidebarplugin.cpp
    rexsessions.cpp
INSTALL_NAMESPACE
    "konsoleplugins"
)

configure_file(konsole_rexsidebar.in.json konsole_rexsidebar.json)
target_link_libraries(konsole_rexsidebarplugin
    konsoleprivate
    konsoleapp
)
