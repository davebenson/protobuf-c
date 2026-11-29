/*
 * Copyright (c) 2026, The protobuf-c authors.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *
 *     * Redistributions in binary form must reproduce the above copyright
 *       notice, this list of conditions and the following disclaimer in the
 *       documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*! \file
 * \brief protobuf-c public API for the type registry.
 */

#ifndef PROTOBUF_C_REGISTRY_H
#define PROTOBUF_C_REGISTRY_H

#include <stddef.h>

#include "protobuf-c.h"

PROTOBUF_C__BEGIN_DECLS

/**
 * \defgroup registry Type registry
 *
 * A registry finds message, enum and service descriptors by name, and lists
 * them. It is what is needed wherever a name has to be turned into a type at
 * run time: the type of a `google.protobuf.Any` for JSON, a method for a gateway,
 * the messages of a package for a tool.
 *
~~~{.c}
ProtobufCRegistry *reg = protobuf_c_registry_new(NULL);

// the message, and everything its fields refer to
protobuf_c_registry_add_message_deep(reg, &foo__bar__descriptor);
protobuf_c_registry_add_service(reg, &foo__bar_service__descriptor);

const ProtobufCMessageDescriptor *d =
        protobuf_c_registry_find_message(reg, "foo.Bar.Nested");

// everything in the package "foo", in order
ProtobufCRegistryNamespace *ns = protobuf_c_registry_find_namespace(reg, "foo");
for (size_t i = 0; i < protobuf_c_registry_namespace_n_messages(ns); i++)
        puts(protobuf_c_registry_namespace_message(ns, i)->name);
~~~
 *
 * Names are the qualified names of the .proto language ("foo.bar.Baz"), as in
 * the `name` member of the descriptors; a leading '.' is accepted in lookups.
 *
 * **Namespaces.** The names form a tree of ::ProtobufCRegistryNamespace: each
 * dotted prefix of a name is one, so "foo.bar.Baz" is in the namespace "foo.bar"
 * of the namespace "foo" of the root (whose name is ""). The registry does not
 * know which prefixes are packages and which are messages, and does not need
 * to: a message `Outer` has its nested types in the namespace "Outer" of its
 * own namespace, next to itself. In one namespace, a name is used by at most one
 * message, enum or service (as in the .proto language); a namespace of the
 * same name may exist besides.
 *
 * **Lifetime.** The registry holds pointers to descriptors, which it does not
 * copy or own: they must outlive it (descriptors of generated code do). It
 * owns only its own tables, which protobuf_c_registry_free() frees.
 *
 * A registry may be searched by several threads at once, but not while it is
 * being changed.
 *
 * @{
 */

typedef struct ProtobufCRegistry ProtobufCRegistry;
typedef struct ProtobufCRegistryNamespace ProtobufCRegistryNamespace;

/** Make an empty registry. `allocator` may be NULL for malloc and free. NULL
 *  on out of memory. */
PROTOBUF_C__API
ProtobufCRegistry *
protobuf_c_registry_new(ProtobufCAllocator *allocator);

/** Free the registry and its namespaces (not the descriptors). NULL is
 *  allowed. */
PROTOBUF_C__API
void
protobuf_c_registry_free(ProtobufCRegistry *registry);

/**
 * Add a descriptor. Returns true, also if this very descriptor is already in
 * the registry (adding is idempotent). Returns false, and sets the text that
 * protobuf_c_registry_error() returns, if the name is not a valid one, is
 * already used in its namespace by another descriptor (even if it describes the
 * same type: say, from a second copy of the same generated code), or memory
 * ran out. A failed call adds no descriptor.
 */
PROTOBUF_C__API
protobuf_c_boolean
protobuf_c_registry_add_message(ProtobufCRegistry *registry,
				const ProtobufCMessageDescriptor *descriptor);

PROTOBUF_C__API
protobuf_c_boolean
protobuf_c_registry_add_enum(ProtobufCRegistry *registry,
			     const ProtobufCEnumDescriptor *descriptor);

PROTOBUF_C__API
protobuf_c_boolean
protobuf_c_registry_add_service(ProtobufCRegistry *registry,
				const ProtobufCServiceDescriptor *descriptor);

/**
 * Add a message and all the messages and enums that its fields refer to, and
 * they refer to... (the closure of what the generated descriptors point to,
 * which includes the entries of maps). Stops at the first failure; what was
 * added before stays.
 */
PROTOBUF_C__API
protobuf_c_boolean
protobuf_c_registry_add_message_deep(ProtobufCRegistry *registry,
				     const ProtobufCMessageDescriptor *descriptor);

/** Add a service, and the input and output messages of its methods, deeply
 *  (see protobuf_c_registry_add_message_deep()). */
PROTOBUF_C__API
protobuf_c_boolean
protobuf_c_registry_add_service_deep(ProtobufCRegistry *registry,
				     const ProtobufCServiceDescriptor *descriptor);

/** What went wrong in the last failed call that added something; "" if
 *  nothing has. Valid until the next such call. */
PROTOBUF_C__API
const char *
protobuf_c_registry_error(const ProtobufCRegistry *registry);

/** @name Lookup by qualified name
 *  NULL if there is none. A leading '.' is ignored. @{ */
PROTOBUF_C__API
const ProtobufCMessageDescriptor *
protobuf_c_registry_find_message(const ProtobufCRegistry *registry, const char *name);

PROTOBUF_C__API
const ProtobufCEnumDescriptor *
protobuf_c_registry_find_enum(const ProtobufCRegistry *registry, const char *name);

PROTOBUF_C__API
const ProtobufCServiceDescriptor *
protobuf_c_registry_find_service(const ProtobufCRegistry *registry, const char *name);

/** The namespace of that qualified name ("foo.bar"); "" is the root. */
PROTOBUF_C__API
ProtobufCRegistryNamespace *
protobuf_c_registry_find_namespace(const ProtobufCRegistry *registry, const char *name);
/** @} */

/** The root namespace, whose name is "" and which has no parent. */
PROTOBUF_C__API
ProtobufCRegistryNamespace *
protobuf_c_registry_root(const ProtobufCRegistry *registry);

/**
 * @name Namespaces
 * What is in a namespace is kept in order of name (byte-wise), so that
 * iterating gives the same order every time. The pointers are valid until the
 * registry is freed, whatever is added meanwhile; the counts are of the moment.
 * @{
 */

/** The unqualified name ("bar" in "foo.bar"); "" for the root. */
PROTOBUF_C__API
const char *
protobuf_c_registry_namespace_name(const ProtobufCRegistryNamespace *ns);

/** The qualified name ("foo.bar"); "" for the root. */
PROTOBUF_C__API
const char *
protobuf_c_registry_namespace_full_name(const ProtobufCRegistryNamespace *ns);

/** The enclosing namespace, NULL for the root. */
PROTOBUF_C__API
ProtobufCRegistryNamespace *
protobuf_c_registry_namespace_parent(const ProtobufCRegistryNamespace *ns);

PROTOBUF_C__API
size_t
protobuf_c_registry_namespace_n_namespaces(const ProtobufCRegistryNamespace *ns);
PROTOBUF_C__API
ProtobufCRegistryNamespace *
protobuf_c_registry_namespace_namespace(const ProtobufCRegistryNamespace *ns, size_t i);

PROTOBUF_C__API
size_t
protobuf_c_registry_namespace_n_messages(const ProtobufCRegistryNamespace *ns);
PROTOBUF_C__API
const ProtobufCMessageDescriptor *
protobuf_c_registry_namespace_message(const ProtobufCRegistryNamespace *ns, size_t i);

PROTOBUF_C__API
size_t
protobuf_c_registry_namespace_n_enums(const ProtobufCRegistryNamespace *ns);
PROTOBUF_C__API
const ProtobufCEnumDescriptor *
protobuf_c_registry_namespace_enum(const ProtobufCRegistryNamespace *ns, size_t i);

PROTOBUF_C__API
size_t
protobuf_c_registry_namespace_n_services(const ProtobufCRegistryNamespace *ns);
PROTOBUF_C__API
const ProtobufCServiceDescriptor *
protobuf_c_registry_namespace_service(const ProtobufCRegistryNamespace *ns, size_t i);

/** Lookup by unqualified name within this namespace; NULL if none. */
PROTOBUF_C__API
ProtobufCRegistryNamespace *
protobuf_c_registry_namespace_find_namespace(const ProtobufCRegistryNamespace *ns,
					     const char *name);
PROTOBUF_C__API
const ProtobufCMessageDescriptor *
protobuf_c_registry_namespace_find_message(const ProtobufCRegistryNamespace *ns,
					   const char *name);
PROTOBUF_C__API
const ProtobufCEnumDescriptor *
protobuf_c_registry_namespace_find_enum(const ProtobufCRegistryNamespace *ns,
					const char *name);
PROTOBUF_C__API
const ProtobufCServiceDescriptor *
protobuf_c_registry_namespace_find_service(const ProtobufCRegistryNamespace *ns,
					   const char *name);
/** @} */

/**
 * @name Iterating everything below a namespace
 * Call `fn` for every message (enum, service) in the namespace and in all the
 * namespaces below it: first those of the namespace, then those of each
 * child in order, depth first. `fn` returns true to go on; if it returns
 * false, the walk stops and the function returns false.
 * @{
 */
typedef protobuf_c_boolean (*ProtobufCRegistryMessageFn)(
	const ProtobufCMessageDescriptor *descriptor, void *user_data);
typedef protobuf_c_boolean (*ProtobufCRegistryEnumFn)(
	const ProtobufCEnumDescriptor *descriptor, void *user_data);
typedef protobuf_c_boolean (*ProtobufCRegistryServiceFn)(
	const ProtobufCServiceDescriptor *descriptor, void *user_data);

PROTOBUF_C__API
protobuf_c_boolean
protobuf_c_registry_namespace_foreach_message(const ProtobufCRegistryNamespace *ns,
					      ProtobufCRegistryMessageFn fn,
					      void *user_data);
PROTOBUF_C__API
protobuf_c_boolean
protobuf_c_registry_namespace_foreach_enum(const ProtobufCRegistryNamespace *ns,
					   ProtobufCRegistryEnumFn fn, void *user_data);
PROTOBUF_C__API
protobuf_c_boolean
protobuf_c_registry_namespace_foreach_service(const ProtobufCRegistryNamespace *ns,
					      ProtobufCRegistryServiceFn fn,
					      void *user_data);
/** @} */

/** @} */

PROTOBUF_C__END_DECLS

#endif /* PROTOBUF_C_REGISTRY_H */
