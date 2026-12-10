/*
 * The part of UEFI OpenDuet gives: the tables and protocols as the UEFI specification lays them out (2.10), each
 * member in its place, so that a program built for any UEFI finds them where it looks.
 */
#ifndef OPEN_DUET_EFI_H
#define OPEN_DUET_EFI_H

#include <stddef.h>
#include <stdint.h>

typedef uint64_t efi_status;
typedef void *efi_handle;
typedef void *efi_event;
typedef uint16_t char16;

#define EFI_ERR(n)                      (0x8000000000000000ULL | (n))
#define EFI_SUCCESS                     0
#define EFI_INVALID_PARAMETER           EFI_ERR(2)
#define EFI_UNSUPPORTED                 EFI_ERR(3)
#define EFI_BUFFER_TOO_SMALL            EFI_ERR(5)
#define EFI_NOT_READY                   EFI_ERR(6)
#define EFI_OUT_OF_RESOURCES            EFI_ERR(9)
#define EFI_NOT_FOUND                   EFI_ERR(14)
#define EFI_BAD_BUFFER_SIZE             EFI_ERR(4)
#define EFI_DEVICE_ERROR                EFI_ERR(7)
#define EFI_WRITE_PROTECTED             EFI_ERR(8)
#define EFI_MEDIA_CHANGED               EFI_ERR(13)

typedef struct {
	uint32_t a;
	uint16_t b, c;
	uint8_t d[8];
} efi_guid;

#define EFI_GOP_GUID            { 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } }
#define EFI_LOADED_IMAGE_GUID   { 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_BLOCK_IO_GUID       { 0x964e5b21, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_DEVICE_PATH_GUID    { 0x09576e91, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_PARTITION_INFO_GUID { 0x8cf2f62c, 0xbc9b, 0x4821, { 0x80, 0x8d, 0xec, 0x9e, 0xc4, 0x21, 0xa1, 0xa0 } }
#define EFI_DTB_TABLE_GUID      { 0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } }

typedef struct {
	uint64_t signature;
	uint32_t revision, header_size, crc32, reserved;
} efi_table_header;

/* memory */
enum {
	EfiReservedMemoryType, EfiLoaderCode, EfiLoaderData, EfiBootServicesCode, EfiBootServicesData,
	EfiRuntimeServicesCode, EfiRuntimeServicesData, EfiConventionalMemory,
};
enum { AllocateAnyPages, AllocateMaxAddress, AllocateAddress };

typedef struct {
	uint32_t type, pad;
	uint64_t physical_start, virtual_start, pages, attribute;
	uint64_t spare;                         /* (descriptors of 48 bytes, as EDK2 gives them) */
} efi_memory_descriptor;

#define EFI_MEMORY_WB                   0x8ULL

/* storage: Block I/O (revision 1) of a whole logical unit */
typedef struct {
	uint32_t media_id;
	uint8_t removable, present, logical, read_only, write_caching;
	uint32_t block_size, io_align;
	uint64_t last_block;
} efi_block_io_media;

typedef struct efi_block_io {
	uint64_t revision;
	efi_block_io_media *media;
	efi_status (*reset)(struct efi_block_io *, int);
	efi_status (*read_blocks)(struct efi_block_io *, uint32_t, uint64_t, uint64_t, void *);
	efi_status (*write_blocks)(struct efi_block_io *, uint32_t, uint64_t, uint64_t, void *);
	efi_status (*flush_blocks)(struct efi_block_io *);
} efi_block_io;

/* text */
typedef struct efi_simple_text_output {
	efi_status (*reset)(struct efi_simple_text_output *, int);
	efi_status (*output_string)(struct efi_simple_text_output *, const char16 *);
	efi_status (*test_string)(struct efi_simple_text_output *, const char16 *);
	efi_status (*query_mode)(struct efi_simple_text_output *, uint64_t, uint64_t *, uint64_t *);
	efi_status (*set_mode)(struct efi_simple_text_output *, uint64_t);
	efi_status (*set_attribute)(struct efi_simple_text_output *, uint64_t);
	efi_status (*clear_screen)(struct efi_simple_text_output *);
	efi_status (*set_cursor_position)(struct efi_simple_text_output *, uint64_t, uint64_t);
	efi_status (*enable_cursor)(struct efi_simple_text_output *, int);
	struct {
		int32_t max_mode, mode, attribute, cursor_column, cursor_row;
		uint8_t cursor_visible;
	} *mode;
} efi_simple_text_output;

typedef struct {
	uint16_t scan_code;
	char16 unicode_char;
} efi_input_key;

typedef struct efi_simple_text_input {
	efi_status (*reset)(struct efi_simple_text_input *, int);
	efi_status (*read_key_stroke)(struct efi_simple_text_input *, efi_input_key *);
	efi_event wait_for_key;
} efi_simple_text_input;

/* the display */
typedef struct {
	uint32_t version, width, height, pixel_format;
	uint32_t pixel_masks[4];
	uint32_t pixels_per_scanline;
} efi_gop_mode_info;

typedef struct {
	uint32_t max_mode, mode;
	efi_gop_mode_info *info;
	uint64_t size_of_info;
	uint64_t fb_base;
	uint64_t fb_size;
} efi_gop_mode;

typedef struct efi_gop {
	efi_status (*query_mode)(struct efi_gop *, uint32_t, uint64_t *, efi_gop_mode_info **);
	efi_status (*set_mode)(struct efi_gop *, uint32_t);
	efi_status (*blt)(struct efi_gop *, void *, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t);
	efi_gop_mode *mode;
} efi_gop;

#define PixelBlueGreenRedReserved8BitPerColor   1

/* the program started */
typedef struct {
	uint32_t revision, pad;
	efi_handle parent_handle;
	struct efi_system_table *system_table;
	efi_handle device_handle;
	void *file_path;
	void *reserved;
	uint32_t load_options_size, pad2;
	void *load_options;
	void *image_base;
	uint64_t image_size;
	uint32_t image_code_type, image_data_type;
	efi_status (*unload)(efi_handle);
} efi_loaded_image;

/* the services, every member in its place */
typedef struct {
	efi_table_header hdr;
	uint64_t (*raise_tpl)(uint64_t);
	void (*restore_tpl)(uint64_t);
	efi_status (*allocate_pages)(int, int, uint64_t, uint64_t *);
	efi_status (*free_pages)(uint64_t, uint64_t);
	efi_status (*get_memory_map)(uint64_t *, efi_memory_descriptor *, uint64_t *, uint64_t *, uint32_t *);
	efi_status (*allocate_pool)(int, uint64_t, void **);
	efi_status (*free_pool)(void *);
	efi_status (*create_event)(uint32_t, uint64_t, void *, void *, efi_event *);
	efi_status (*set_timer)(efi_event, int, uint64_t);
	efi_status (*wait_for_event)(uint64_t, efi_event *, uint64_t *);
	efi_status (*signal_event)(efi_event);
	efi_status (*close_event)(efi_event);
	efi_status (*check_event)(efi_event);
	efi_status (*install_protocol_interface)(efi_handle *, const efi_guid *, int, void *);
	efi_status (*reinstall_protocol_interface)(efi_handle, const efi_guid *, void *, void *);
	efi_status (*uninstall_protocol_interface)(efi_handle, const efi_guid *, void *);
	efi_status (*handle_protocol)(efi_handle, const efi_guid *, void **);
	void *reserved;
	efi_status (*register_protocol_notify)(const efi_guid *, efi_event, void **);
	efi_status (*locate_handle)(int, const efi_guid *, void *, uint64_t *, efi_handle *);
	efi_status (*locate_device_path)(const efi_guid *, void **, efi_handle *);
	efi_status (*install_configuration_table)(const efi_guid *, void *);
	efi_status (*load_image)(int, efi_handle, void *, void *, uint64_t, efi_handle *);
	efi_status (*start_image)(efi_handle, uint64_t *, char16 **);
	efi_status (*exit)(efi_handle, efi_status, uint64_t, char16 *);
	efi_status (*unload_image)(efi_handle);
	efi_status (*exit_boot_services)(efi_handle, uint64_t);
	efi_status (*get_next_monotonic_count)(uint64_t *);
	efi_status (*stall)(uint64_t);
	efi_status (*set_watchdog_timer)(uint64_t, uint64_t, uint64_t, char16 *);
	efi_status (*connect_controller)(efi_handle, efi_handle *, void *, int);
	efi_status (*disconnect_controller)(efi_handle, efi_handle, efi_handle);
	efi_status (*open_protocol)(efi_handle, const efi_guid *, void **, efi_handle, efi_handle, uint32_t);
	efi_status (*close_protocol)(efi_handle, const efi_guid *, efi_handle, efi_handle);
	efi_status (*open_protocol_information)(efi_handle, const efi_guid *, void **, uint64_t *);
	efi_status (*protocols_per_handle)(efi_handle, efi_guid ***, uint64_t *);
	efi_status (*locate_handle_buffer)(int, const efi_guid *, void *, uint64_t *, efi_handle **);
	efi_status (*locate_protocol)(const efi_guid *, void *, void **);
	efi_status (*install_multiple_protocol_interfaces)(efi_handle *, ...);
	efi_status (*uninstall_multiple_protocol_interfaces)(efi_handle, ...);
	efi_status (*calculate_crc32)(const void *, uint64_t, uint32_t *);
	void (*copy_mem)(void *, const void *, uint64_t);
	void (*set_mem)(void *, uint64_t, uint8_t);
	efi_status (*create_event_ex)(uint32_t, uint64_t, void *, const void *, const efi_guid *, efi_event *);
} efi_boot_services;

typedef struct {
	efi_table_header hdr;
	efi_status (*get_time)(void *, void *);
	efi_status (*set_time)(void *);
	efi_status (*get_wakeup_time)(uint8_t *, uint8_t *, void *);
	efi_status (*set_wakeup_time)(uint8_t, void *);
	efi_status (*set_virtual_address_map)(uint64_t, uint64_t, uint32_t, efi_memory_descriptor *);
	efi_status (*convert_pointer)(uint64_t, void **);
	efi_status (*get_variable)(const char16 *, const efi_guid *, uint32_t *, uint64_t *, void *);
	efi_status (*get_next_variable_name)(uint64_t *, char16 *, efi_guid *);
	efi_status (*set_variable)(const char16 *, const efi_guid *, uint32_t, uint64_t, const void *);
	efi_status (*get_next_high_monotonic_count)(uint32_t *);
	void (*reset_system)(int, efi_status, uint64_t, const void *);
	efi_status (*update_capsule)(void **, uint64_t, uint64_t);
	efi_status (*query_capsule_capabilities)(void **, uint64_t, uint64_t *, int *);
	efi_status (*query_variable_info)(uint32_t, uint64_t *, uint64_t *, uint64_t *);
} efi_runtime_services;

typedef struct {
	efi_guid guid;
	void *table;
} efi_configuration_table;

typedef struct efi_system_table {
	efi_table_header hdr;
	const char16 *firmware_vendor;
	uint32_t firmware_revision, pad;
	efi_handle console_in_handle;
	efi_simple_text_input *con_in;
	efi_handle console_out_handle;
	efi_simple_text_output *con_out;
	efi_handle standard_error_handle;
	efi_simple_text_output *std_err;
	efi_runtime_services *rt;
	efi_boot_services *bs;
	uint64_t nr_tables;
	efi_configuration_table *tables;
} efi_system_table;

#endif
