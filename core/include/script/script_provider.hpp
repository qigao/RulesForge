#pragma once

#include "script/script_service.h"
#include <cmeta/plugin_decl.h>
#include <cstdio>

inline int rf_script_failure(rf_script_diagnostic& diag, int status, char const* message) {
  diag = {};
  diag.status = status;
  std::snprintf(diag.message, sizeof(diag.message), "%s", message);
  return status;
}

// Assemble one ACE provider from the three typed operations in its implementation TU.
#define RF_SCRIPT_EXPORTS(X)                                                                        \
  X(interface, (salts_service_host_provider, &rf_provider), RF_SCRIPT_PROVIDER_EXPORT,                \
    SALTS_SERVICE_HOST_PROVIDER_CONTRACT_ID, SALTS_SERVICE_HOST_PROVIDER_CONTRACT_VERSION, 0)

#define RF_SCRIPT_PLUGIN(Plugin, Name, Component)                                                   \
  namespace {                                                                                      \
  CMETA_IMPLEMENTS(rf_script_service, rf_impl, 0u, .open = open_impl, .invoke = invoke_impl,            \
                   .close = close_impl);                                                           \
  cmeta_component(Component, cmeta_provides(rf_script_service));                                    \
  int rf_marker;                                                                                   \
  cmeta_status rf_project(void *, const cmeta_object_ref *object, const cmeta_interface_desc *type,  \
                          cmeta_interface_projection *out) {                                       \
    if (!cmeta_interface_desc_equal(type, rf_script_service_interface()))                            \
      return CMETA_TRAIT_MISSING;                                                                  \
    *out = {sizeof(*out), rf_script_service_interface(), object->object, &rf_impl_vtable};            \
    return CMETA_OK;                                                                               \
  }                                                                                               \
  cmeta_status rf_create(void *, const cmeta_data_desc *, const void *,                              \
                         const salts_configurator_dependency *, size_t count, cmeta_object_ref *out) { \
    if (count) return CMETA_INVALID_ARGUMENT;                                                      \
    return cmeta_object_borrow(out, &rf_marker, &cmeta_data_int, nullptr);                            \
  }                                                                                               \
  const cmeta_object_interface_provider rf_interfaces = {sizeof(rf_interfaces), nullptr, rf_project}; \
  const salts_configurator_provider_binding rf_binding = {                                          \
      sizeof(rf_binding), SALTS_CONFIGURATOR_PROVIDER_BINDING_ABI_VERSION,                            \
      cmeta_component_meta(Component), nullptr, &rf_interfaces, rf_create, nullptr, nullptr};         \
  const salts_configurator_provider_binding *rf_get_binding(void *) { return &rf_binding; }          \
  CMETA_IMPLEMENTS(salts_service_host_provider, rf_provider_impl, 0u, .get_binding = rf_get_binding); \
  salts_service_host_provider rf_provider = {                                                       \
      const_cast<salts_configurator_provider_binding *>(&rf_binding), &rf_provider_impl_vtable};      \
  }                                                                                               \
  CMETA_PLUGIN_DECLARE(Plugin, Name, (0, 1, 0), RF_SCRIPT_EXPORTS, CMETA_PLUGIN_PASSIVE());
