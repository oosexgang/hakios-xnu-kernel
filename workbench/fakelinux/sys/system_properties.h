/* As much of Android's <sys/system_properties.h> as umk asks for, for the build machine (workbench/um_tree_test.c answers) */
#ifndef FAKE_SYS_SYSTEM_PROPERTIES_H
#define FAKE_SYS_SYSTEM_PROPERTIES_H

#define PROP_VALUE_MAX  92
int __system_property_get(const char *name, char *value);

#endif
