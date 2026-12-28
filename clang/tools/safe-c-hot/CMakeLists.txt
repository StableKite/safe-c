# A test tool, never installed or packaged: ninja -C build.noindex safe-c-hot
set(LLVM_LINK_COMPONENTS
  ${LLVM_TARGETS_TO_BUILD}
  Support
  )

add_clang_executable(safe-c-hot
  SafeCHot.cpp
  )
set_target_properties(safe-c-hot PROPERTIES EXCLUDE_FROM_ALL ON)

clang_target_link_libraries(safe-c-hot
  PRIVATE
  clangAST
  clangBasic
  clangFrontend
  clangFrontendTool
  clangLex
  )
