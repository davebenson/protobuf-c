/*
 * Manifests: three .proto files (two of them in one package) compiled in one
 * run of protoc with the generator option manifest-tag=mt, which gives each a
 * manifest and the run mt-register.pb-c.[ch] with mt__register_all().
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mt-register.pb-c.h"
#include "t/manifest/a.pb-c.h"
#include "t/manifest/b.pb-c.h"
#include "t/manifest/sub/c.pb-c.h"

/* ---- an allocator that counts, and can be made to fail ---- */

typedef struct {
	long live, allocs, fail_after;
} Counter;

static void *
count_alloc(void *data, size_t size)
{
	Counter *c = data;

	if (c->fail_after >= 0 && c->allocs >= c->fail_after)
		return NULL;
	c->allocs++;
	c->live++;
	return malloc(size);
}

static void
count_free(void *data, void *p)
{
	Counter *c = data;

	if (p != NULL)
		c->live--;
	free(p);
}

static protobuf_c_boolean
count_message(const ProtobufCMessageDescriptor *d, void *data)
{
	(void) d;
	(*(int *) data)++;
	return 1;
}

static protobuf_c_boolean
count_enum(const ProtobufCEnumDescriptor *d, void *data)
{
	(void) d;
	(*(int *) data)++;
	return 1;
}

static protobuf_c_boolean
count_service(const ProtobufCServiceDescriptor *d, void *data)
{
	(void) d;
	(*(int *) data)++;
	return 1;
}

static void
counts(ProtobufCRegistry *reg, int *messages, int *enums, int *services)
{
	ProtobufCRegistryNamespace *root = protobuf_c_registry_root(reg);

	*messages = *enums = *services = 0;
	protobuf_c_registry_namespace_foreach_message(root, count_message, messages);
	protobuf_c_registry_namespace_foreach_enum(root, count_enum, enums);
	protobuf_c_registry_namespace_foreach_service(root, count_service, services);
}

/* ---- tests ---- */

static void
test_the_manifests(void)
{
	const ProtobufCManifest *a, *b, *c;

	/* the list of the run, in the order of the command line */
	assert(mt__n_manifests == 3);
	a = mt__manifests[0];
	b = mt__manifests[1];
	c = mt__manifests[2];
	assert(a == &mt__t_2fmanifest_2fa_2eproto__manifest);
	assert(b == &mt__t_2fmanifest_2fb_2eproto__manifest);
	assert(c == &mt__t_2fmanifest_2fsub_2fc_2eproto__manifest);
	assert(a->struct_size == sizeof(ProtobufCManifest));

	/* a.proto: each message before those in it, then the enums of the file,
	 * then those nested in messages, then the services */
	assert(a->n_messages == 4);
	assert(a->messages[0] == &mt__core__point__descriptor);
	assert(a->messages[1] == &mt__core__shape__descriptor);
	assert(a->messages[2] == &mt__core__shape__corner__descriptor);
	assert(strcmp(a->messages[3]->name, "mt.core.Shape.NamedEntry") == 0);
	assert(a->n_enums == 2);
	assert(a->enums[0] == &mt__core__color__descriptor);
	assert(a->enums[1] == &mt__core__shape__kind__descriptor);
	assert(a->n_services == 1 && a->services[0] == &mt__core__draw__descriptor);
	/* b.proto, in the same package */
	assert(b->n_messages == 2 && b->messages[0] == &mt__core__line__descriptor &&
	       b->messages[1] == &mt__core__circle__descriptor);
	assert(b->n_enums == 0 && b->enums == NULL && b->n_services == 0 && b->services == NULL);
	/* sub/c.proto */
	assert(c->n_messages == 1 && c->messages[0] == &mt__extra__scene__descriptor);
	assert(c->n_enums == 1 && c->enums[0] == &mt__extra__mode__descriptor);
}

static void
test_register_all(void)
{
	ProtobufCRegistry *reg = protobuf_c_registry_new(NULL);
	ProtobufCRegistryNamespace *core;
	int m, e, s;

	assert(mt__register_all(reg));
	counts(reg, &m, &e, &s);
	assert(m == 7 && e == 3 && s == 1);
	assert(protobuf_c_registry_find_message(reg, "mt.core.Point") == &mt__core__point__descriptor);
	assert(protobuf_c_registry_find_message(reg, "mt.core.Shape.Corner") ==
	       &mt__core__shape__corner__descriptor);
	assert(protobuf_c_registry_find_message(reg, "mt.extra.Scene") ==
	       &mt__extra__scene__descriptor);
	assert(protobuf_c_registry_find_enum(reg, "mt.core.Shape.Kind") ==
	       &mt__core__shape__kind__descriptor);
	assert(protobuf_c_registry_find_service(reg, "mt.core.Draw") == &mt__core__draw__descriptor);

	/* one package in two files is one namespace */
	core = protobuf_c_registry_find_namespace(reg, "mt.core");
	assert(core != NULL && protobuf_c_registry_namespace_n_messages(core) == 4);
	assert(strcmp(protobuf_c_registry_namespace_message(core, 0)->short_name, "Circle") == 0);
	assert(strcmp(protobuf_c_registry_namespace_message(core, 1)->short_name, "Line") == 0);
	assert(strcmp(protobuf_c_registry_namespace_message(core, 2)->short_name, "Point") == 0);
	assert(strcmp(protobuf_c_registry_namespace_message(core, 3)->short_name, "Shape") == 0);
	assert(protobuf_c_registry_namespace_n_enums(core) == 1 &&
	       protobuf_c_registry_namespace_n_services(core) == 1);

	/* again, and by pieces: the same descriptors are fine */
	assert(mt__register_all(reg));
	assert(protobuf_c_registry_add_manifest(reg, mt__manifests[0]));
	assert(protobuf_c_registry_add_manifests(reg, 2, mt__manifests + 1));
	counts(reg, &m, &e, &s);
	assert(m == 7 && e == 3 && s == 1);
	protobuf_c_registry_free(reg);

	/* one at a time reaches the same */
	reg = protobuf_c_registry_new(NULL);
	assert(protobuf_c_registry_add_manifest(reg, &mt__t_2fmanifest_2fsub_2fc_2eproto__manifest));
	assert(protobuf_c_registry_add_manifest(reg, &mt__t_2fmanifest_2fa_2eproto__manifest));
	assert(protobuf_c_registry_add_manifest(reg, &mt__t_2fmanifest_2fb_2eproto__manifest));
	counts(reg, &m, &e, &s);
	assert(m == 7 && e == 3 && s == 1);
	protobuf_c_registry_free(reg);
}

static void
test_conflicts(void)
{
	ProtobufCRegistry *reg = protobuf_c_registry_new(NULL);
	ProtobufCMessageDescriptor other = mt__core__line__descriptor;
	int m, e, s;

	/* another descriptor of the name "mt.core.Line": nothing of the run goes in */
	assert(protobuf_c_registry_add_message(reg, &other));
	assert(!mt__register_all(reg));
	assert(strstr(protobuf_c_registry_error(reg), "mt.core.Line") != NULL);
	assert(protobuf_c_registry_find_message(reg, "mt.core.Point") == NULL);
	assert(protobuf_c_registry_find_message(reg, "mt.extra.Scene") == NULL);
	assert(protobuf_c_registry_find_namespace(reg, "mt.extra") == NULL);
	counts(reg, &m, &e, &s);
	assert(m == 1 && e == 0 && s == 0);
	protobuf_c_registry_free(reg);

	/* an enum of a name that a message of the run has */
	reg = protobuf_c_registry_new(NULL);
	{
		ProtobufCEnumDescriptor e2 = mt__core__color__descriptor;

		e2.name = "mt.core.Point";
		assert(protobuf_c_registry_add_enum(reg, &e2));
		assert(!mt__register_all(reg));
		counts(reg, &m, &e, &s);
		assert(m == 0 && e == 1 && s == 0);
	}
	protobuf_c_registry_free(reg);

	/* two manifests that use a name for different descriptors */
	reg = protobuf_c_registry_new(NULL);
	{
		const ProtobufCMessageDescriptor *l1[] = { &mt__core__line__descriptor,
							   &mt__core__point__descriptor };
		const ProtobufCMessageDescriptor *l2[] = { &other };
		ProtobufCManifest m1 = { sizeof(ProtobufCManifest), 2, l1, 0, NULL, 0, NULL };
		ProtobufCManifest m2 = { sizeof(ProtobufCManifest), 1, l2, 0, NULL, 0, NULL };
		const ProtobufCManifest *both[] = { &m1, &m2 };
		const ProtobufCManifest *twice[] = { &m1, &m1 };

		assert(!protobuf_c_registry_add_manifests(reg, 2, both));
		assert(strstr(protobuf_c_registry_error(reg), "two descriptors") != NULL);
		counts(reg, &m, &e, &s);
		assert(m == 0);
		/* the same one in two is not a conflict */
		assert(protobuf_c_registry_add_manifests(reg, 2, twice));
		counts(reg, &m, &e, &s);
		assert(m == 2);
	}
	protobuf_c_registry_free(reg);

	/* what is not a manifest */
	reg = protobuf_c_registry_new(NULL);
	{
		const ProtobufCMessageDescriptor *bad[] = { NULL };
		ProtobufCManifest has_null = { sizeof(ProtobufCManifest), 1, bad, 0, NULL, 0, NULL };
		ProtobufCManifest unnamed_desc;
		ProtobufCMessageDescriptor unnamed = mt__core__point__descriptor;
		const ProtobufCMessageDescriptor *un[] = { &unnamed };
		/* a manifest of an older, smaller structure: only what it covers is read */
		ProtobufCManifest small = { sizeof(size_t), 99, NULL, 99, NULL, 99, NULL };
		const ProtobufCManifest *null_one[] = { NULL };

		assert(!protobuf_c_registry_add_manifests(reg, 1, null_one));
		assert(!protobuf_c_registry_add_manifest(reg, &has_null));
		unnamed.name = "a..b";
		memset(&unnamed_desc, 0, sizeof unnamed_desc);
		unnamed_desc.struct_size = sizeof unnamed_desc;
		unnamed_desc.n_messages = 1;
		unnamed_desc.messages = un;
		assert(!protobuf_c_registry_add_manifest(reg, &unnamed_desc));
		assert(protobuf_c_registry_add_manifest(reg, &small));	/* nothing in it */
		assert(protobuf_c_registry_add_manifests(reg, 0, NULL));
		counts(reg, &m, &e, &s);
		assert(m == 0 && e == 0 && s == 0);
	}
	protobuf_c_registry_free(reg);
}

static void
test_memory(void)
{
	Counter c = { 0, 0, -1 };
	ProtobufCAllocator a = { count_alloc, count_free, &c };
	long fail;
	int n_ok = 0;

	for (fail = 0; fail < 300; fail++) {
		ProtobufCRegistry *reg;

		c.live = c.allocs = 0;
		c.fail_after = fail;
		reg = protobuf_c_registry_new(&a);
		if (reg != NULL) {
			if (mt__register_all(reg)) {
				int m, e, s;

				n_ok++;
				counts(reg, &m, &e, &s);
				assert(m == 7 && e == 3 && s == 1);
			}
			protobuf_c_registry_free(reg);
		}
		assert(c.live == 0);
	}
	assert(n_ok > 0);
}

int
main(void)
{
	test_the_manifests();
	test_register_all();
	test_conflicts();
	test_memory();
	puts("manifest: ok");
	return 0;
}
