#pragma once
#include <cstddef>
#include <cstdint>
enum { heif_error_Ok = 0 };
struct heif_error { int code; };
struct heif_context;
struct heif_image_handle;
typedef uint32_t heif_item_id;
inline heif_context* heif_context_alloc() { return nullptr; }
inline heif_error heif_context_read_from_memory_without_copy(heif_context*, const void*, size_t, const void*) { return { 1 }; }
inline heif_error heif_context_get_primary_image_handle(heif_context*, heif_image_handle**) { return { 1 }; }
inline int heif_image_handle_get_number_of_metadata_blocks(heif_image_handle*, const char*) { return 0; }
inline int heif_image_handle_get_list_of_metadata_block_IDs(heif_image_handle*, const char*, heif_item_id*, int) { return 0; }
inline size_t heif_image_handle_get_metadata_size(heif_image_handle*, heif_item_id) { return 0; }
inline heif_error heif_image_handle_get_metadata(heif_image_handle*, heif_item_id, void*) { return { 1 }; }
inline void heif_image_handle_release(heif_image_handle*) {}
inline void heif_context_free(heif_context*) {}
