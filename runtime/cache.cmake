# Where Preflash keeps what it downloads, so that a clean build folder needn't fetch it again.
# Shared by the runtime's own build and by project.cmake, which fetches components of its own.
if(APPLE)
  set(preflash_cache "$ENV{HOME}/Library/Caches/preflash")
elseif(IS_ABSOLUTE "$ENV{XDG_CACHE_HOME}")
  set(preflash_cache "$ENV{XDG_CACHE_HOME}/preflash")
else()
  set(preflash_cache "$ENV{HOME}/.cache/preflash")
endif()
