# Examples.
#
# Copyright 2026 Titan Virtual Corp.
# SPDX-License-Identifier: Apache-2.0
#
# These link eventium::eventium -- the installed library, with hidden
# visibility -- and include only <eventium/eventium.h>. That is deliberate:
# if an example needs something the public header does not declare or the
# shared object does not export, it fails to build here rather than being
# discovered by the first person who installs the package.
#
# Listed explicitly rather than globbed, unlike tests/: each example is
# documentation and is added on purpose. A stray .c file here should not
# silently become part of what we ship as teaching material.

set(EVENTIUM_EXAMPLES
    health        # no credential required
    api_keys      # a paged collection, read through the page reader
    chat_stream)  # NDJSON, and how a 200 can still be a failed turn

foreach(name IN LISTS EVENTIUM_EXAMPLES)
    add_executable(eventium_example_${name} ${name}.c)
    set_target_properties(eventium_example_${name} PROPERTIES OUTPUT_NAME ${name})
    target_link_libraries(eventium_example_${name} PRIVATE eventium::eventium)
    target_compile_options(eventium_example_${name} PRIVATE
        ${EVENTIUM_C_WARNINGS} ${EVENTIUM_SANITIZE_FLAGS})
endforeach()

# Not installed: they are source to read and copy, and a package manager
# should not drop binaries named `health` into anyone's PATH.
