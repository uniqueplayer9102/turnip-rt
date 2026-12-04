/* SPDX-License-Identifier: MIT */
/* Assertions must remain active even when a caller builds with -DNDEBUG. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "rd_subgroup.h"

/* The extracted layout keeps its real fields. Only the unused runtime base is
 * substituted, avoiding the full driver/generated-header dependency graph. */
struct vk_descriptor_set_layout { unsigned char unused_runtime_base; };
#include "descriptor_types_under_test.h"
#include "descriptor_validators_under_test.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define SEED UINT64_C(0x8f15cbe4d203976a)
#define MAX_BINDINGS 16
#define MAX_SLOTS 1024
#define GENERATED_LAYOUTS 8192
#define GENERATED_SUBGROUP_CASES 50000
#define MAX_CHAIN 8

static uint64_t random_state = SEED;
static uint64_t case_number;
static uint64_t descriptor_cases, binding_cases, workgroup_cases, stage_cases;

/* Fixed-width xorshift64*: identical cases on host and phone. */
static uint32_t
random_u32(void)
{
   random_state ^= random_state >> 12;
   random_state ^= random_state << 25;
   random_state ^= random_state >> 27;
   return (uint32_t)((random_state * UINT64_C(2685821657736338717)) >> 32);
}

static uint32_t
choose(uint32_t count)
{
   assert(count);
   return random_u32() % count;
}

static void
fail(const char *property, bool expected, bool actual)
{
   fprintf(stderr, "%s mismatch seed=0x%016" PRIx64 " case=%" PRIu64
           " expected=%u actual=%u\n", property, SEED, case_number,
           (unsigned)expected, (unsigned)actual);
   abort();
}

struct slot_model {
   bool present;
   VkDescriptorType type;
   VkShaderStageFlags stages;
   bool immutable;
};

struct descriptor_model {
   uint32_t descriptor_count;
   uint32_t binding_count;
   uint32_t binding_numbers[MAX_BINDINGS];
   struct slot_model slots[MAX_SLOTS];
};

struct fixture {
   struct rd_set_layout *layout;
   struct descriptor_model model;
};

static void
reset_fixture(struct fixture *fixture)
{
   memset(fixture->layout, 0, sizeof(*fixture->layout) +
          MAX_BINDINGS * sizeof(fixture->layout->bindings[0]));
   memset(&fixture->model, 0, sizeof(fixture->model));
}

/* Construct both representations from binding inputs. The oracle expands the
 * input once into slots; it never searches the driver's binding intervals. */
static void
add_binding(struct fixture *fixture, uint32_t number, uint32_t slot,
            uint32_t count, VkDescriptorType type, VkShaderStageFlags stages,
            bool immutable)
{
   struct rd_set_layout *layout = fixture->layout;
   struct descriptor_model *model = &fixture->model;
   assert(layout->binding_count < MAX_BINDINGS);
   assert(slot <= MAX_SLOTS && count <= MAX_SLOTS - slot);
   assert(!model->binding_count ||
          model->binding_numbers[model->binding_count - 1] < number);
   layout->bindings[layout->binding_count++] = (struct rd_binding) {
      .binding = number,
      .count = count,
      .slot = slot,
      .type = type,
      .stages = stages,
      .immutable_offset = immutable ? layout->immutable_count : UINT32_MAX,
   };
   if (immutable)
      layout->immutable_count += count;
   layout->descriptor_count = slot + count;
   layout->pool_descriptor_count = layout->descriptor_count;
   model->binding_numbers[model->binding_count++] = number;
   model->descriptor_count = slot + count;
   for (uint32_t i = 0; i < count; i++) {
      assert(!model->slots[slot + i].present);
      model->slots[slot + i] = (struct slot_model) {
         .present = true, .type = type, .stages = stages, .immutable = immutable,
      };
   }
}

static bool
reference_span(const struct descriptor_model *model, uint32_t first,
               VkDescriptorType type, uint32_t count)
{
   const uint64_t end = (uint64_t)first + count;
   if (first > model->descriptor_count || end > model->descriptor_count)
      return false;
   for (uint64_t i = first; i < end; i++) {
      const struct slot_model *slot = &model->slots[i];
      if (!slot->present || slot->type != type)
         return false;
      /* This helper's contract is coverage/type, not Vulkan update rollover:
       * stages, immutable presence and numeric binding gaps impose no extra
       * constraint here. They are retained/generated and varied below. */
   }
   return true;
}

static void
dump_descriptor(const struct fixture *fixture, uint32_t first,
                VkDescriptorType type, uint32_t count)
{
   fprintf(stderr, "first=%" PRIu32 " count=%" PRIu32 " type=%d descriptors=%" PRIu32
           " bindings=%" PRIu32 "\n", first, count, (int)type,
           fixture->layout->descriptor_count, fixture->layout->binding_count);
   for (uint32_t i = 0; i < fixture->layout->binding_count; i++) {
      const struct rd_binding *binding = &fixture->layout->bindings[i];
      fprintf(stderr, "  binding=%" PRIu32 " slot=%" PRIu32 " count=%" PRIu32
              " type=%d stages=0x%x immutable=%" PRIu32 "\n",
              binding->binding, binding->slot, binding->count, (int)binding->type,
              binding->stages, binding->immutable_offset);
   }
}

static void
check_span(struct fixture *fixture, uint32_t first, VkDescriptorType type,
           uint32_t count)
{
   case_number++;
   descriptor_cases++;
   const bool expected = reference_span(&fixture->model, first, type, count);
   const bool actual = rd_descriptor_span_valid(fixture->layout, first, type, count);
   if (expected != actual) {
      dump_descriptor(fixture, first, type, count);
      fail("descriptor span", expected, actual);
   }
}

/* Binary search of the independently retained sorted input binding numbers,
 * unlike the production helper's linear scan of rd_binding structures. */
static void
check_binding(struct fixture *fixture, uint32_t number)
{
   case_number++;
   binding_cases++;
   uint32_t low = 0, high = fixture->model.binding_count;
   while (low < high) {
      uint32_t middle = low + (high - low) / 2;
      if (fixture->model.binding_numbers[middle] < number)
         low = middle + 1;
      else
         high = middle;
   }
   const struct rd_binding *expected =
      low < fixture->model.binding_count && fixture->model.binding_numbers[low] == number
      ? &fixture->layout->bindings[low] : NULL;
   const struct rd_binding *actual = rd_find_binding(fixture->layout, number);
   if (expected != actual) {
      fprintf(stderr, "binding lookup number=%" PRIu32 " expected_index=%" PRIu32 "\n",
              number, low);
      dump_descriptor(fixture, 0, VK_DESCRIPTOR_TYPE_SAMPLER, 0);
      fail("binding lookup", expected != NULL, actual != NULL);
   }
}

static const VkDescriptorType descriptor_types[] = {
   VK_DESCRIPTOR_TYPE_SAMPLER,
   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
   VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
   VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
   VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
   VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
   VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
   VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
};

static const VkShaderStageFlags shader_stages[] = {
   0, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
   VK_SHADER_STAGE_COMPUTE_BIT,
   VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
   VK_SHADER_STAGE_ALL,
};

static bool
sampler_type(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_SAMPLER ||
          type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}

static void
descriptor_boundaries(struct fixture *fixture)
{
   struct query { uint32_t first, count; VkDescriptorType type; bool expected; };
   const struct query empty[] = {
      {0, 0, VK_DESCRIPTOR_TYPE_MAX_ENUM, true},
      {0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, false},
      {1, 0, VK_DESCRIPTOR_TYPE_SAMPLER, false},
      {UINT32_MAX, 0, VK_DESCRIPTOR_TYPE_SAMPLER, false},
      {0, UINT32_MAX, VK_DESCRIPTOR_TYPE_SAMPLER, false},
   };
   reset_fixture(fixture);
   for (unsigned i = 0; i < ARRAY_SIZE(empty); i++) {
      assert(reference_span(&fixture->model, empty[i].first, empty[i].type,
                            empty[i].count) == empty[i].expected);
      check_span(fixture, empty[i].first, empty[i].type, empty[i].count);
   }
   check_binding(fixture, 0);
   check_binding(fixture, UINT32_MAX);

   /* Adjacent slot runs need not have consecutive binding numbers, matching
    * stages or matching immutable presence for rd_descriptor_span_valid. */
   reset_fixture(fixture);
   add_binding(fixture, 0, 0, 2, VK_DESCRIPTOR_TYPE_SAMPLER,
               VK_SHADER_STAGE_VERTEX_BIT, true);
   add_binding(fixture, UINT32_MAX, 2, 3, VK_DESCRIPTOR_TYPE_SAMPLER,
               VK_SHADER_STAGE_COMPUTE_BIT, false);
   const struct query edges[] = {
      {0, 5, VK_DESCRIPTOR_TYPE_SAMPLER, true},
      {1, 3, VK_DESCRIPTOR_TYPE_SAMPLER, true},
      {2, 3, VK_DESCRIPTOR_TYPE_SAMPLER, true},
      {4, 1, VK_DESCRIPTOR_TYPE_SAMPLER, true},
      {5, 0, VK_DESCRIPTOR_TYPE_MAX_ENUM, true},
      {6, 0, VK_DESCRIPTOR_TYPE_SAMPLER, false},
      {5, 1, VK_DESCRIPTOR_TYPE_SAMPLER, false},
      {0, 6, VK_DESCRIPTOR_TYPE_SAMPLER, false},
      {0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, false},
      {0, 0, VK_DESCRIPTOR_TYPE_MAX_ENUM, true},
      {UINT32_MAX, 1, VK_DESCRIPTOR_TYPE_SAMPLER, false},
      {1, UINT32_MAX, VK_DESCRIPTOR_TYPE_SAMPLER, false},
      {UINT32_MAX, UINT32_MAX, VK_DESCRIPTOR_TYPE_SAMPLER, false},
   };
   for (unsigned i = 0; i < ARRAY_SIZE(edges); i++) {
      assert(reference_span(&fixture->model, edges[i].first, edges[i].type,
                            edges[i].count) == edges[i].expected);
      check_span(fixture, edges[i].first, edges[i].type, edges[i].count);
   }
   check_binding(fixture, 0);
   check_binding(fixture, 1);
   check_binding(fixture, UINT32_MAX - 1);
   check_binding(fixture, UINT32_MAX);

   /* Same-type runs versus mismatched types at each possible boundary. */
   for (unsigned a = 0; a < ARRAY_SIZE(descriptor_types); a++) {
      for (unsigned b = 0; b < ARRAY_SIZE(descriptor_types); b++) {
         reset_fixture(fixture);
         add_binding(fixture, 4, 0, 2, descriptor_types[a], 0, false);
         add_binding(fixture, 9, 2, 2, descriptor_types[b], VK_SHADER_STAGE_ALL, false);
         for (uint32_t first = 0; first <= 5; first++)
            for (uint32_t count = 0; count <= 5; count++)
               check_span(fixture, first, descriptor_types[a], count);
      }
   }

   /* Sparse metadata robustness: a numeric binding hole above was valid;
    * this deliberately malformed layout has an unbacked descriptor slot. */
   reset_fixture(fixture);
   add_binding(fixture, 1, 0, 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0, false);
   add_binding(fixture, 7, 3, 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0, false);
   for (uint32_t first = 0; first <= 6; first++)
      for (uint32_t count = 0; count <= 6; count++)
         check_span(fixture, first, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, count);
   assert(!reference_span(&fixture->model, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3));

   reset_fixture(fixture);
   add_binding(fixture, UINT32_MAX, 0, MAX_SLOTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
               VK_SHADER_STAGE_ALL, false);
   check_span(fixture, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, MAX_SLOTS);
   check_span(fixture, MAX_SLOTS - 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1);
   check_span(fixture, MAX_SLOTS - 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2);
   check_span(fixture, MAX_SLOTS, VK_DESCRIPTOR_TYPE_MAX_ENUM, 0);
   check_span(fixture, UINT32_MAX - MAX_SLOTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, MAX_SLOTS);
   check_binding(fixture, UINT32_MAX);
}

static void
generated_descriptors(struct fixture *fixture)
{
   for (unsigned iteration = 0; iteration < GENERATED_LAYOUTS; iteration++) {
      reset_fixture(fixture);
      const uint32_t bindings = choose(MAX_BINDINGS + 1);
      uint32_t number = choose(8);
      const VkDescriptorType common_type = descriptor_types[choose(ARRAY_SIZE(descriptor_types))];
      for (uint32_t i = 0; i < bindings; i++) {
         number += 1 + choose(5);
         if (i + 1 == bindings && choose(8) == 0)
            number = UINT32_MAX;
         const VkDescriptorType type = choose(2) ? common_type :
            descriptor_types[choose(ARRAY_SIZE(descriptor_types))];
         const uint32_t count = 1 + choose(8);
         add_binding(fixture, number, fixture->layout->descriptor_count, count,
                     type, shader_stages[choose(ARRAY_SIZE(shader_stages))],
                     sampler_type(type) && choose(2));
         check_binding(fixture, number);
         check_binding(fixture, number - 1);
         const struct rd_binding *binding = &fixture->layout->bindings[i];
         check_span(fixture, binding->slot, type, count);
         check_span(fixture, binding->slot + count - 1, type, 1);
      }
      const uint32_t total = fixture->model.descriptor_count;
      check_binding(fixture, random_u32());
      check_binding(fixture, UINT32_MAX);
      check_span(fixture, total, VK_DESCRIPTOR_TYPE_MAX_ENUM, 0);
      check_span(fixture, total + 1, common_type, 0);
      check_span(fixture, 0, common_type, total);
      check_span(fixture, UINT32_MAX, common_type, 0);
      check_span(fixture, 1, common_type, UINT32_MAX);
      for (unsigned query = 0; query < 12; query++) {
         const uint32_t first = choose(4) == 0 ? random_u32() : choose(total + 3);
         const uint32_t count = choose(4) == 0 ? random_u32() : choose(total + 3);
         const VkDescriptorType type = choose(8) == 0 ? VK_DESCRIPTOR_TYPE_MAX_ENUM :
            descriptor_types[choose(ARRAY_SIZE(descriptor_types))];
         check_span(fixture, first, type, count);
      }

      /* Keep the original oracle, but replace every stage/immutable attribute
       * with another valid choice. Coverage/type results must be unchanged. */
      fixture->layout->immutable_count = 0;
      for (uint32_t i = 0; i < bindings; i++) {
         struct rd_binding *binding = &fixture->layout->bindings[i];
         binding->stages = fixture->model.slots[binding->slot].stages == VK_SHADER_STAGE_ALL
            ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL;
         const bool immutable = sampler_type(binding->type) &&
            !fixture->model.slots[binding->slot].immutable;
         binding->immutable_offset = immutable ? fixture->layout->immutable_count : UINT32_MAX;
         if (immutable)
            fixture->layout->immutable_count += binding->count;
         check_span(fixture, binding->slot, binding->type, binding->count);
         if (i + 1 < bindings)
            check_span(fixture, binding->slot + binding->count - 1, binding->type, 2);
      }
   }
}

/* Divide the remaining invocation budget before consuming a dimension. No
 * multiplication is performed, including for UINT32_MAX in all dimensions. */
static bool
reference_workgroup(VkPipelineShaderStageCreateFlags flags,
                    const uint32_t size[3], uint32_t max_invocations)
{
   if (size[2] > RD_MAX_WORKGROUP_DEPTH)
      return false;
   uint32_t remaining = max_invocations;
   for (unsigned i = 0; i < 3; i++) {
      if (!size[i] || size[i] > remaining)
         return false;
      remaining /= size[i];
   }
   return !(flags & VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT) ||
          (size[0] & 15) == 0;
}

static void
check_workgroup(VkPipelineShaderStageCreateFlags flags, const uint32_t size[3],
                uint32_t max_invocations)
{
   case_number++;
   workgroup_cases++;
   const bool expected = reference_workgroup(flags, size, max_invocations);
   const bool actual = rd_subgroup_workgroup_valid(flags, size, max_invocations);
   if (expected != actual) {
      fprintf(stderr, "workgroup={%" PRIu32 ",%" PRIu32 ",%" PRIu32
              "} max=%" PRIu32 " flags=0x%x\n",
              size[0], size[1], size[2], max_invocations, flags);
      fail("subgroup workgroup", expected, actual);
   }
}

static const VkPipelineShaderStageCreateFlags stage_flags[] = {
   0,
   VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT,
   VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
   VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT |
      VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
   UINT32_C(0x80000000), UINT32_MAX,
};

static void
workgroup_properties(void)
{
   const uint32_t edges[] = {
      0, 1, 2, 15, 16, 17, 31, 32, 63, 64, 127, 128, 255, 256, 257,
      65535, 65536, UINT32_MAX - 1, UINT32_MAX,
   };
   const uint32_t limits[] = {0, 1, 15, 16, 255, 256, 257, 65536, UINT32_MAX};
   for (unsigned limit = 0; limit < ARRAY_SIZE(limits); limit++) {
      for (unsigned x = 0; x < ARRAY_SIZE(edges); x++) {
         for (unsigned y = 0; y < ARRAY_SIZE(edges); y++) {
            for (unsigned z = 0; z < ARRAY_SIZE(edges); z++) {
               const uint32_t size[] = {edges[x], edges[y], edges[z]};
               check_workgroup(0, size, limits[limit]);
               check_workgroup(VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
                               size, limits[limit]);
            }
         }
      }
   }
   for (unsigned i = 0; i < GENERATED_SUBGROUP_CASES; i++) {
      uint32_t size[3];
      uint32_t limit;
      switch (i % 4) {
      case 0: {
         /* Guaranteed valid limits, then optionally require full subgroups. */
         size[0] = 1 + choose(16);
         size[1] = 1 + choose(8);
         size[2] = 1 + choose(4);
         limit = size[0] * size[1] * size[2] + choose(8);
         break;
      }
      case 1: {
         /* Guaranteed full subgroups; perturb the product limit by +/- one. */
         size[0] = 16 * (1 + choose(16));
         size[1] = 1 + choose(8);
         size[2] = 1 + choose(4);
         limit = size[0] * size[1] * size[2] + choose(3) - 1;
         break;
      }
      case 2:
         for (unsigned j = 0; j < 3; j++)
            size[j] = random_u32();
         limit = random_u32();
         break;
      default:
         for (unsigned j = 0; j < 3; j++)
            size[j] = edges[choose(ARRAY_SIZE(edges))];
         limit = limits[choose(ARRAY_SIZE(limits))];
         break;
      }
      check_workgroup(stage_flags[choose(ARRAY_SIZE(stage_flags))], size, limit);
   }
}

/* The oracle uses the generated node descriptions, not a second traversal or
 * cast of the linked pNext chain supplied to the implementation. */
struct chain_model {
   uint32_t count;
   bool required[MAX_CHAIN];
   uint32_t sizes[MAX_CHAIN];
};

union stage_node {
   VkPipelineShaderStageRequiredSubgroupSizeCreateInfo required;
   VkPipelineRobustnessCreateInfo ignored;
};

struct stage_fixture {
   VkPipelineShaderStageCreateInfo stage;
   union stage_node nodes[MAX_CHAIN];
   struct chain_model model;
};

static const VkShaderStageFlagBits pipeline_stages[] = {
   VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_VERTEX_BIT,
   VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_GEOMETRY_BIT,
   VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
   VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
   VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT,
   VK_SHADER_STAGE_ALL_GRAPHICS, VK_SHADER_STAGE_ALL,
};

static const uint32_t required_sizes[] = {
   0, 1, 8, 15, 16, 17, 32, 64, UINT32_MAX,
};

static bool
reference_stage(VkPipelineShaderStageCreateFlags flags, VkShaderStageFlagBits stage,
                bool size_control, bool full_subgroups, const struct chain_model *model)
{
   /* Express flag validity as the four permitted values, not a complemented
    * bitmask. A required-size node allows exactly 16 on compute with control. */
   if (flags != stage_flags[0] && flags != stage_flags[1] &&
       flags != stage_flags[2] && flags != stage_flags[3])
      return false;
   const bool varying = flags == stage_flags[1] || flags == stage_flags[3];
   const bool full = flags == stage_flags[2] || flags == stage_flags[3];
   if (varying && !size_control)
      return false;
   if (full && (!full_subgroups || stage != VK_SHADER_STAGE_COMPUTE_BIT))
      return false;
   for (uint32_t i = 0; i < model->count; i++) {
      if (model->required[i] &&
          (!size_control || stage != VK_SHADER_STAGE_COMPUTE_BIT || varying ||
           model->sizes[i] != 16))
         return false;
   }
   return true;
}

static void
build_chain(struct stage_fixture *fixture)
{
   /* Every node has its real Vulkan type, size and alignment. Ignored
    * robustness nodes have a valid common prefix and default behaviors.
    * Links point forward and terminate at NULL. Repeated nodes are explicit
    * structural robustness cases, not claimed Vulkan-valid create infos. */
   for (uint32_t i = 0; i < fixture->model.count; i++) {
      const void *next = i + 1 < fixture->model.count ? &fixture->nodes[i + 1] : NULL;
      if (fixture->model.required[i]) {
         fixture->nodes[i].required = (VkPipelineShaderStageRequiredSubgroupSizeCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
            .pNext = next,
            .requiredSubgroupSize = fixture->model.sizes[i],
         };
      } else {
         fixture->nodes[i].ignored = (VkPipelineRobustnessCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO,
            .pNext = next,
         };
      }
   }
   fixture->stage.pNext = fixture->model.count ? &fixture->nodes[0] : NULL;
}

static void
check_stage(struct stage_fixture *fixture, bool size_control, bool full_subgroups)
{
   case_number++;
   stage_cases++;
   const bool expected = reference_stage(fixture->stage.flags, fixture->stage.stage,
                                        size_control, full_subgroups, &fixture->model);
   const bool actual = rd_subgroup_stage_valid(&fixture->stage, size_control, full_subgroups);
   if (expected != actual) {
      fprintf(stderr, "stage=0x%x flags=0x%x control=%u full=%u nodes=%" PRIu32 "\n",
              fixture->stage.stage, fixture->stage.flags, (unsigned)size_control,
              (unsigned)full_subgroups, fixture->model.count);
      for (uint32_t i = 0; i < fixture->model.count; i++)
         fprintf(stderr, "  node=%" PRIu32 " required=%u size=%" PRIu32 "\n",
                 i, (unsigned)fixture->model.required[i], fixture->model.sizes[i]);
      fail("subgroup stage", expected, actual);
   }
}

static void
stage_properties(void)
{
   struct stage_fixture fixture = {0};
   fixture.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
   /* Exhaust flags/features/stages with required nodes at head/middle/tail,
    * and include a null chain, unknown-only chain and conflicting duplicates. */
   for (unsigned flags = 0; flags < ARRAY_SIZE(stage_flags); flags++) {
      for (unsigned stage = 0; stage < ARRAY_SIZE(pipeline_stages); stage++) {
         fixture.stage.flags = stage_flags[flags];
         fixture.stage.stage = pipeline_stages[stage];
         for (unsigned size = 0; size < ARRAY_SIZE(required_sizes); size++) {
            for (unsigned pattern = 0; pattern < 7; pattern++) {
               memset(&fixture.model, 0, sizeof(fixture.model));
               fixture.model.count = pattern == 0 ? 0 : 3;
               if (pattern >= 2) {
                  const unsigned position = (pattern - 2) % 3;
                  fixture.model.required[position] = true;
                  fixture.model.sizes[position] = required_sizes[size];
               }
               if (pattern >= 5) {
                  fixture.model.required[2] = true;
                  fixture.model.sizes[2] = pattern == 5 ? 16 : 17;
               }
               build_chain(&fixture);
               for (unsigned features = 0; features < 4; features++)
                  check_stage(&fixture, features & 1, features & 2);
            }
         }
      }
   }
   for (unsigned i = 0; i < GENERATED_SUBGROUP_CASES; i++) {
      fixture.stage.flags = i % 7 == 0 ? random_u32() :
         stage_flags[choose(ARRAY_SIZE(stage_flags))];
      fixture.stage.stage = pipeline_stages[choose(ARRAY_SIZE(pipeline_stages))];
      memset(&fixture.model, 0, sizeof(fixture.model));
      fixture.model.count = choose(MAX_CHAIN + 1);
      bool has_required = false;
      for (uint32_t j = 0; j < fixture.model.count; j++) {
         /* Most chains have at most one required-size node; every fourth
          * iteration also exercises duplicate/conflicting nodes. */
         fixture.model.required[j] = choose(3) == 0 && (!has_required || i % 4 == 0);
         has_required |= fixture.model.required[j];
         fixture.model.sizes[j] = choose(4) == 0 ? random_u32() :
            required_sizes[choose(ARRAY_SIZE(required_sizes))];
      }
      bool size_control = choose(2), full_subgroups = choose(2);
      if (i % 5 == 0) {
         /* Guaranteed accepting create-info shape: compute, enabled features,
          * up to one required and one ignored node, explicit size 16. */
         fixture.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
         fixture.stage.flags = choose(2) ? 0 :
            VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
         size_control = full_subgroups = true;
         fixture.model.count = choose(3);
         for (uint32_t j = 0; j < fixture.model.count; j++) {
            fixture.model.required[j] = j == i % 2;
            fixture.model.sizes[j] = 16;
         }
      }
      build_chain(&fixture);
      check_stage(&fixture, size_control, full_subgroups);
   }
}

int
main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   printf("VALIDATOR_PROPERTIES seed=0x%016" PRIx64 "\n", SEED);
   struct fixture fixture = {0};
   fixture.layout = calloc(1, sizeof(*fixture.layout) +
                           MAX_BINDINGS * sizeof(fixture.layout->bindings[0]));
   assert(fixture.layout);
   descriptor_boundaries(&fixture);
   generated_descriptors(&fixture);
   free(fixture.layout);
   workgroup_properties();
   stage_properties();
   printf("VALIDATOR_PROPERTIES PASS seed=0x%016" PRIx64
          " descriptor=%" PRIu64 " binding=%" PRIu64
          " workgroup=%" PRIu64 " stage=%" PRIu64 " cases=%" PRIu64 "\n",
          SEED, descriptor_cases, binding_cases, workgroup_cases, stage_cases, case_number);
   return 0;
}
