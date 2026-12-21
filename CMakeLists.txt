cmake_minimum_required(VERSION 3.20)
project(rclemel NONE)
find_package(ament_cmake REQUIRED)

# The Pome as colcon-emela packages use it: sources, the interface generator and the C flags.
set(pome share/${PROJECT_NAME}/emela)
install(FILES Pome.toml DESTINATION ${pome})
install(DIRECTORY src DESTINATION ${pome})
install(DIRECTORY tools/rosidl_generator_emela DESTINATION ${pome}/tools PATTERN __pycache__ EXCLUDE)
install(PROGRAMS tools/cc_args.sh DESTINATION ${pome}/tools)
ament_index_register_resource(emela_packages CONTENT ${pome})

ament_package()
