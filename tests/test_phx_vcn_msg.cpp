//
//  test_phx_vcn_msg.cpp — the RDECODE message definitions against Mesa's own C structs.
//
//  CPU only: no register, buffer or device is touched. tests/phx_vcn_msg_mesa.h is a verbatim excerpt
//  of Mesa src/amd/common/ac_vcn_dec.h (MIT); this test compiles those C structs beside the C++ ones
//  of src/amd/phx_vcn_msg.h and requires every constant, every struct size and every field offset
//  and array extent to agree. The excerpt also carries every numeric RDECODE_* constant so that the
//  constants of phx_vcn_msg.h are compared with the definitions they came from.
//
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "phx_vcn_msg_mesa.h"
#include "amd/phx_vcn_msg.h"

using namespace phx_vcn_msg;

static int checks;

// (name, ours, mesa)
#define X(name, ours, mesa) \
    do { \
        if ((ours) != (mesa)) { \
            printf("%s: ours %zu, mesa %zu\n", #name, (size_t)(ours), (size_t)(mesa)); \
            checks = -1; \
        } else { \
            checks++; \
        } \
    } while (0);

static void layout() {
    X(SIZE_DECODEBUFFER, sizeof(phx_vcn_msg::DecodeBuffer), sizeof(rvcn_decode_buffer_t))
    X(OFF_DECODEBUFFER_VALID_BUF_FLAG, offsetof(phx_vcn_msg::DecodeBuffer, validBufFlag), offsetof(rvcn_decode_buffer_t, valid_buf_flag))
    X(OFF_DECODEBUFFER_MSG_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, msgBufferAddressHi), offsetof(rvcn_decode_buffer_t, msg_buffer_address_hi))
    X(OFF_DECODEBUFFER_MSG_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, msgBufferAddressLo), offsetof(rvcn_decode_buffer_t, msg_buffer_address_lo))
    X(OFF_DECODEBUFFER_DPB_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, dpbBufferAddressHi), offsetof(rvcn_decode_buffer_t, dpb_buffer_address_hi))
    X(OFF_DECODEBUFFER_DPB_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, dpbBufferAddressLo), offsetof(rvcn_decode_buffer_t, dpb_buffer_address_lo))
    X(OFF_DECODEBUFFER_TARGET_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, targetBufferAddressHi), offsetof(rvcn_decode_buffer_t, target_buffer_address_hi))
    X(OFF_DECODEBUFFER_TARGET_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, targetBufferAddressLo), offsetof(rvcn_decode_buffer_t, target_buffer_address_lo))
    X(OFF_DECODEBUFFER_SESSION_CONTEX_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, sessionContexBufferAddressHi), offsetof(rvcn_decode_buffer_t, session_contex_buffer_address_hi))
    X(OFF_DECODEBUFFER_SESSION_CONTEX_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, sessionContexBufferAddressLo), offsetof(rvcn_decode_buffer_t, session_contex_buffer_address_lo))
    X(OFF_DECODEBUFFER_BITSTREAM_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, bitstreamBufferAddressHi), offsetof(rvcn_decode_buffer_t, bitstream_buffer_address_hi))
    X(OFF_DECODEBUFFER_BITSTREAM_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, bitstreamBufferAddressLo), offsetof(rvcn_decode_buffer_t, bitstream_buffer_address_lo))
    X(OFF_DECODEBUFFER_CONTEXT_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, contextBufferAddressHi), offsetof(rvcn_decode_buffer_t, context_buffer_address_hi))
    X(OFF_DECODEBUFFER_CONTEXT_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, contextBufferAddressLo), offsetof(rvcn_decode_buffer_t, context_buffer_address_lo))
    X(OFF_DECODEBUFFER_FEEDBACK_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, feedbackBufferAddressHi), offsetof(rvcn_decode_buffer_t, feedback_buffer_address_hi))
    X(OFF_DECODEBUFFER_FEEDBACK_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, feedbackBufferAddressLo), offsetof(rvcn_decode_buffer_t, feedback_buffer_address_lo))
    X(OFF_DECODEBUFFER_LUMA_HIST_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, lumaHistBufferAddressHi), offsetof(rvcn_decode_buffer_t, luma_hist_buffer_address_hi))
    X(OFF_DECODEBUFFER_LUMA_HIST_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, lumaHistBufferAddressLo), offsetof(rvcn_decode_buffer_t, luma_hist_buffer_address_lo))
    X(OFF_DECODEBUFFER_PROB_TBL_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, probTblBufferAddressHi), offsetof(rvcn_decode_buffer_t, prob_tbl_buffer_address_hi))
    X(OFF_DECODEBUFFER_PROB_TBL_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, probTblBufferAddressLo), offsetof(rvcn_decode_buffer_t, prob_tbl_buffer_address_lo))
    X(OFF_DECODEBUFFER_SCLR_COEFF_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, sclrCoeffBufferAddressHi), offsetof(rvcn_decode_buffer_t, sclr_coeff_buffer_address_hi))
    X(OFF_DECODEBUFFER_SCLR_COEFF_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, sclrCoeffBufferAddressLo), offsetof(rvcn_decode_buffer_t, sclr_coeff_buffer_address_lo))
    X(OFF_DECODEBUFFER_IT_SCLR_TABLE_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, itSclrTableBufferAddressHi), offsetof(rvcn_decode_buffer_t, it_sclr_table_buffer_address_hi))
    X(OFF_DECODEBUFFER_IT_SCLR_TABLE_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, itSclrTableBufferAddressLo), offsetof(rvcn_decode_buffer_t, it_sclr_table_buffer_address_lo))
    X(OFF_DECODEBUFFER_SCLR_TARGET_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, sclrTargetBufferAddressHi), offsetof(rvcn_decode_buffer_t, sclr_target_buffer_address_hi))
    X(OFF_DECODEBUFFER_SCLR_TARGET_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, sclrTargetBufferAddressLo), offsetof(rvcn_decode_buffer_t, sclr_target_buffer_address_lo))
    X(OFF_DECODEBUFFER_SUBSAMPLE_HI, offsetof(phx_vcn_msg::DecodeBuffer, subsampleHi), offsetof(rvcn_decode_buffer_t, subsample_hi))
    X(OFF_DECODEBUFFER_SUBSAMPLE_LO, offsetof(phx_vcn_msg::DecodeBuffer, subsampleLo), offsetof(rvcn_decode_buffer_t, subsample_lo))
    X(OFF_DECODEBUFFER_MPEG2_PIC_PARAM_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, mpeg2PicParamBufferAddressHi), offsetof(rvcn_decode_buffer_t, mpeg2_pic_param_buffer_address_hi))
    X(OFF_DECODEBUFFER_MPEG2_PIC_PARAM_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, mpeg2PicParamBufferAddressLo), offsetof(rvcn_decode_buffer_t, mpeg2_pic_param_buffer_address_lo))
    X(OFF_DECODEBUFFER_MPEG2_MB_CONTROL_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, mpeg2MbControlBufferAddressHi), offsetof(rvcn_decode_buffer_t, mpeg2_mb_control_buffer_address_hi))
    X(OFF_DECODEBUFFER_MPEG2_MB_CONTROL_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, mpeg2MbControlBufferAddressLo), offsetof(rvcn_decode_buffer_t, mpeg2_mb_control_buffer_address_lo))
    X(OFF_DECODEBUFFER_MPEG2_IDCT_COEFF_BUFFER_ADDRESS_HI, offsetof(phx_vcn_msg::DecodeBuffer, mpeg2IdctCoeffBufferAddressHi), offsetof(rvcn_decode_buffer_t, mpeg2_idct_coeff_buffer_address_hi))
    X(OFF_DECODEBUFFER_MPEG2_IDCT_COEFF_BUFFER_ADDRESS_LO, offsetof(phx_vcn_msg::DecodeBuffer, mpeg2IdctCoeffBufferAddressLo), offsetof(rvcn_decode_buffer_t, mpeg2_idct_coeff_buffer_address_lo))
    X(SIZE_DECODEIBPACKAGE, sizeof(phx_vcn_msg::DecodeIbPackage), sizeof(rvcn_decode_ib_package_t))
    X(OFF_DECODEIBPACKAGE_PACKAGE_SIZE, offsetof(phx_vcn_msg::DecodeIbPackage, packageSize), offsetof(rvcn_decode_ib_package_t, package_size))
    X(OFF_DECODEIBPACKAGE_PACKAGE_TYPE, offsetof(phx_vcn_msg::DecodeIbPackage, packageType), offsetof(rvcn_decode_ib_package_t, package_type))
    X(SIZE_MESSAGEINDEX, sizeof(phx_vcn_msg::MessageIndex), sizeof(rvcn_dec_message_index_t))
    X(OFF_MESSAGEINDEX_MESSAGE_ID, offsetof(phx_vcn_msg::MessageIndex, messageId), offsetof(rvcn_dec_message_index_t, message_id))
    X(OFF_MESSAGEINDEX_OFFSET, offsetof(phx_vcn_msg::MessageIndex, offset), offsetof(rvcn_dec_message_index_t, offset))
    X(OFF_MESSAGEINDEX_SIZE, offsetof(phx_vcn_msg::MessageIndex, size), offsetof(rvcn_dec_message_index_t, size))
    X(OFF_MESSAGEINDEX_FILLED, offsetof(phx_vcn_msg::MessageIndex, filled), offsetof(rvcn_dec_message_index_t, filled))
    X(SIZE_MESSAGEHEADER, sizeof(phx_vcn_msg::MessageHeader), sizeof(rvcn_dec_message_header_t))
    X(OFF_MESSAGEHEADER_HEADER_SIZE, offsetof(phx_vcn_msg::MessageHeader, headerSize), offsetof(rvcn_dec_message_header_t, header_size))
    X(OFF_MESSAGEHEADER_TOTAL_SIZE, offsetof(phx_vcn_msg::MessageHeader, totalSize), offsetof(rvcn_dec_message_header_t, total_size))
    X(OFF_MESSAGEHEADER_NUM_BUFFERS, offsetof(phx_vcn_msg::MessageHeader, numBuffers), offsetof(rvcn_dec_message_header_t, num_buffers))
    X(OFF_MESSAGEHEADER_MSG_TYPE, offsetof(phx_vcn_msg::MessageHeader, msgType), offsetof(rvcn_dec_message_header_t, msg_type))
    X(OFF_MESSAGEHEADER_STREAM_HANDLE, offsetof(phx_vcn_msg::MessageHeader, streamHandle), offsetof(rvcn_dec_message_header_t, stream_handle))
    X(OFF_MESSAGEHEADER_STATUS_REPORT_FEEDBACK_NUMBER, offsetof(phx_vcn_msg::MessageHeader, statusReportFeedbackNumber), offsetof(rvcn_dec_message_header_t, status_report_feedback_number))
    X(OFF_MESSAGEHEADER_INDEX_FIRST, offsetof(phx_vcn_msg::MessageHeader, index[0]), offsetof(rvcn_dec_message_header_t, index[0]))
    X(SZARR_MESSAGEHEADER_INDEX, sizeof(((phx_vcn_msg::MessageHeader*)0)->index), sizeof(((rvcn_dec_message_header_t*)0)->index))
    X(SIZE_MESSAGECREATE, sizeof(phx_vcn_msg::MessageCreate), sizeof(rvcn_dec_message_create_t))
    X(OFF_MESSAGECREATE_STREAM_TYPE, offsetof(phx_vcn_msg::MessageCreate, streamType), offsetof(rvcn_dec_message_create_t, stream_type))
    X(OFF_MESSAGECREATE_SESSION_FLAGS, offsetof(phx_vcn_msg::MessageCreate, sessionFlags), offsetof(rvcn_dec_message_create_t, session_flags))
    X(OFF_MESSAGECREATE_WIDTH_IN_SAMPLES, offsetof(phx_vcn_msg::MessageCreate, widthInSamples), offsetof(rvcn_dec_message_create_t, width_in_samples))
    X(OFF_MESSAGECREATE_HEIGHT_IN_SAMPLES, offsetof(phx_vcn_msg::MessageCreate, heightInSamples), offsetof(rvcn_dec_message_create_t, height_in_samples))
    X(SIZE_MESSAGEDECODE, sizeof(phx_vcn_msg::MessageDecode), sizeof(rvcn_dec_message_decode_t))
    X(OFF_MESSAGEDECODE_STREAM_TYPE, offsetof(phx_vcn_msg::MessageDecode, streamType), offsetof(rvcn_dec_message_decode_t, stream_type))
    X(OFF_MESSAGEDECODE_DECODE_FLAGS, offsetof(phx_vcn_msg::MessageDecode, decodeFlags), offsetof(rvcn_dec_message_decode_t, decode_flags))
    X(OFF_MESSAGEDECODE_WIDTH_IN_SAMPLES, offsetof(phx_vcn_msg::MessageDecode, widthInSamples), offsetof(rvcn_dec_message_decode_t, width_in_samples))
    X(OFF_MESSAGEDECODE_HEIGHT_IN_SAMPLES, offsetof(phx_vcn_msg::MessageDecode, heightInSamples), offsetof(rvcn_dec_message_decode_t, height_in_samples))
    X(OFF_MESSAGEDECODE_BSD_SIZE, offsetof(phx_vcn_msg::MessageDecode, bsdSize), offsetof(rvcn_dec_message_decode_t, bsd_size))
    X(OFF_MESSAGEDECODE_DPB_SIZE, offsetof(phx_vcn_msg::MessageDecode, dpbSize), offsetof(rvcn_dec_message_decode_t, dpb_size))
    X(OFF_MESSAGEDECODE_DT_SIZE, offsetof(phx_vcn_msg::MessageDecode, dtSize), offsetof(rvcn_dec_message_decode_t, dt_size))
    X(OFF_MESSAGEDECODE_SCT_SIZE, offsetof(phx_vcn_msg::MessageDecode, sctSize), offsetof(rvcn_dec_message_decode_t, sct_size))
    X(OFF_MESSAGEDECODE_SC_COEFF_SIZE, offsetof(phx_vcn_msg::MessageDecode, scCoeffSize), offsetof(rvcn_dec_message_decode_t, sc_coeff_size))
    X(OFF_MESSAGEDECODE_HW_CTXT_SIZE, offsetof(phx_vcn_msg::MessageDecode, hwCtxtSize), offsetof(rvcn_dec_message_decode_t, hw_ctxt_size))
    X(OFF_MESSAGEDECODE_SW_CTXT_SIZE, offsetof(phx_vcn_msg::MessageDecode, swCtxtSize), offsetof(rvcn_dec_message_decode_t, sw_ctxt_size))
    X(OFF_MESSAGEDECODE_PIC_PARAM_SIZE, offsetof(phx_vcn_msg::MessageDecode, picParamSize), offsetof(rvcn_dec_message_decode_t, pic_param_size))
    X(OFF_MESSAGEDECODE_MB_CNTL_SIZE, offsetof(phx_vcn_msg::MessageDecode, mbCntlSize), offsetof(rvcn_dec_message_decode_t, mb_cntl_size))
    X(OFF_MESSAGEDECODE_RESERVED0_FIRST, offsetof(phx_vcn_msg::MessageDecode, reserved0[0]), offsetof(rvcn_dec_message_decode_t, reserved0[0]))
    X(SZARR_MESSAGEDECODE_RESERVED0, sizeof(((phx_vcn_msg::MessageDecode*)0)->reserved0), sizeof(((rvcn_dec_message_decode_t*)0)->reserved0))
    X(OFF_MESSAGEDECODE_DECODE_BUFFER_FLAGS, offsetof(phx_vcn_msg::MessageDecode, decodeBufferFlags), offsetof(rvcn_dec_message_decode_t, decode_buffer_flags))
    X(OFF_MESSAGEDECODE_DB_PITCH, offsetof(phx_vcn_msg::MessageDecode, dbPitch), offsetof(rvcn_dec_message_decode_t, db_pitch))
    X(OFF_MESSAGEDECODE_DB_ALIGNED_HEIGHT, offsetof(phx_vcn_msg::MessageDecode, dbAlignedHeight), offsetof(rvcn_dec_message_decode_t, db_aligned_height))
    X(OFF_MESSAGEDECODE_DB_TILING_MODE, offsetof(phx_vcn_msg::MessageDecode, dbTilingMode), offsetof(rvcn_dec_message_decode_t, db_tiling_mode))
    X(OFF_MESSAGEDECODE_DB_SWIZZLE_MODE, offsetof(phx_vcn_msg::MessageDecode, dbSwizzleMode), offsetof(rvcn_dec_message_decode_t, db_swizzle_mode))
    X(OFF_MESSAGEDECODE_DB_ARRAY_MODE, offsetof(phx_vcn_msg::MessageDecode, dbArrayMode), offsetof(rvcn_dec_message_decode_t, db_array_mode))
    X(OFF_MESSAGEDECODE_DB_FIELD_MODE, offsetof(phx_vcn_msg::MessageDecode, dbFieldMode), offsetof(rvcn_dec_message_decode_t, db_field_mode))
    X(OFF_MESSAGEDECODE_DB_SURF_TILE_CONFIG, offsetof(phx_vcn_msg::MessageDecode, dbSurfTileConfig), offsetof(rvcn_dec_message_decode_t, db_surf_tile_config))
    X(OFF_MESSAGEDECODE_DT_PITCH, offsetof(phx_vcn_msg::MessageDecode, dtPitch), offsetof(rvcn_dec_message_decode_t, dt_pitch))
    X(OFF_MESSAGEDECODE_DT_UV_PITCH, offsetof(phx_vcn_msg::MessageDecode, dtUvPitch), offsetof(rvcn_dec_message_decode_t, dt_uv_pitch))
    X(OFF_MESSAGEDECODE_DT_TILING_MODE, offsetof(phx_vcn_msg::MessageDecode, dtTilingMode), offsetof(rvcn_dec_message_decode_t, dt_tiling_mode))
    X(OFF_MESSAGEDECODE_DT_SWIZZLE_MODE, offsetof(phx_vcn_msg::MessageDecode, dtSwizzleMode), offsetof(rvcn_dec_message_decode_t, dt_swizzle_mode))
    X(OFF_MESSAGEDECODE_DT_ARRAY_MODE, offsetof(phx_vcn_msg::MessageDecode, dtArrayMode), offsetof(rvcn_dec_message_decode_t, dt_array_mode))
    X(OFF_MESSAGEDECODE_DT_FIELD_MODE, offsetof(phx_vcn_msg::MessageDecode, dtFieldMode), offsetof(rvcn_dec_message_decode_t, dt_field_mode))
    X(OFF_MESSAGEDECODE_DT_OUT_FORMAT, offsetof(phx_vcn_msg::MessageDecode, dtOutFormat), offsetof(rvcn_dec_message_decode_t, dt_out_format))
    X(OFF_MESSAGEDECODE_DT_SURF_TILE_CONFIG, offsetof(phx_vcn_msg::MessageDecode, dtSurfTileConfig), offsetof(rvcn_dec_message_decode_t, dt_surf_tile_config))
    X(OFF_MESSAGEDECODE_DT_UV_SURF_TILE_CONFIG, offsetof(phx_vcn_msg::MessageDecode, dtUvSurfTileConfig), offsetof(rvcn_dec_message_decode_t, dt_uv_surf_tile_config))
    X(OFF_MESSAGEDECODE_DT_LUMA_TOP_OFFSET, offsetof(phx_vcn_msg::MessageDecode, dtLumaTopOffset), offsetof(rvcn_dec_message_decode_t, dt_luma_top_offset))
    X(OFF_MESSAGEDECODE_DT_LUMA_BOTTOM_OFFSET, offsetof(phx_vcn_msg::MessageDecode, dtLumaBottomOffset), offsetof(rvcn_dec_message_decode_t, dt_luma_bottom_offset))
    X(OFF_MESSAGEDECODE_DT_CHROMA_TOP_OFFSET, offsetof(phx_vcn_msg::MessageDecode, dtChromaTopOffset), offsetof(rvcn_dec_message_decode_t, dt_chroma_top_offset))
    X(OFF_MESSAGEDECODE_DT_CHROMA_BOTTOM_OFFSET, offsetof(phx_vcn_msg::MessageDecode, dtChromaBottomOffset), offsetof(rvcn_dec_message_decode_t, dt_chroma_bottom_offset))
    X(OFF_MESSAGEDECODE_DT_CHROMAV_TOP_OFFSET, offsetof(phx_vcn_msg::MessageDecode, dtChromaVTopOffset), offsetof(rvcn_dec_message_decode_t, dt_chromaV_top_offset))
    X(OFF_MESSAGEDECODE_DT_CHROMAV_BOTTOM_OFFSET, offsetof(phx_vcn_msg::MessageDecode, dtChromaVBottomOffset), offsetof(rvcn_dec_message_decode_t, dt_chromaV_bottom_offset))
    X(OFF_MESSAGEDECODE_MIF_WRC_EN, offsetof(phx_vcn_msg::MessageDecode, mifWrcEn), offsetof(rvcn_dec_message_decode_t, mif_wrc_en))
    X(OFF_MESSAGEDECODE_DB_PITCH_UV, offsetof(phx_vcn_msg::MessageDecode, dbPitchUv), offsetof(rvcn_dec_message_decode_t, db_pitch_uv))
    X(OFF_MESSAGEDECODE_RESERVED1_FIRST, offsetof(phx_vcn_msg::MessageDecode, reserved1[0]), offsetof(rvcn_dec_message_decode_t, reserved1[0]))
    X(SZARR_MESSAGEDECODE_RESERVED1, sizeof(((phx_vcn_msg::MessageDecode*)0)->reserved1), sizeof(((rvcn_dec_message_decode_t*)0)->reserved1))
    X(SIZE_MESSAGEDYNAMICDPB, sizeof(phx_vcn_msg::MessageDynamicDpb), sizeof(rvcn_dec_message_dynamic_dpb_t2_t))
    X(OFF_MESSAGEDYNAMICDPB_DPBCONFIGFLAGS, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbConfigFlags), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbConfigFlags))
    X(OFF_MESSAGEDYNAMICDPB_DPBLUMAPITCH, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbLumaPitch), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbLumaPitch))
    X(OFF_MESSAGEDYNAMICDPB_DPBLUMAALIGNEDHEIGHT, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbLumaAlignedHeight), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbLumaAlignedHeight))
    X(OFF_MESSAGEDYNAMICDPB_DPBLUMAALIGNEDSIZE, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbLumaAlignedSize), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbLumaAlignedSize))
    X(OFF_MESSAGEDYNAMICDPB_DPBCHROMAPITCH, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbChromaPitch), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbChromaPitch))
    X(OFF_MESSAGEDYNAMICDPB_DPBCHROMAALIGNEDHEIGHT, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbChromaAlignedHeight), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbChromaAlignedHeight))
    X(OFF_MESSAGEDYNAMICDPB_DPBCHROMAALIGNEDSIZE, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbChromaAlignedSize), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbChromaAlignedSize))
    X(OFF_MESSAGEDYNAMICDPB_DPBARRAYSIZE, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbArraySize), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbArraySize))
    X(OFF_MESSAGEDYNAMICDPB_DPBCURRLO, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbCurrLo), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbCurrLo))
    X(OFF_MESSAGEDYNAMICDPB_DPBCURRHI, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbCurrHi), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbCurrHi))
    X(OFF_MESSAGEDYNAMICDPB_DPBADDRLO_FIRST, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbAddrLo[0]), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbAddrLo[0]))
    X(SZARR_MESSAGEDYNAMICDPB_DPBADDRLO, sizeof(((phx_vcn_msg::MessageDynamicDpb*)0)->dpbAddrLo), sizeof(((rvcn_dec_message_dynamic_dpb_t2_t*)0)->dpbAddrLo))
    X(OFF_MESSAGEDYNAMICDPB_DPBADDRHI_FIRST, offsetof(phx_vcn_msg::MessageDynamicDpb, dpbAddrHi[0]), offsetof(rvcn_dec_message_dynamic_dpb_t2_t, dpbAddrHi[0]))
    X(SZARR_MESSAGEDYNAMICDPB_DPBADDRHI, sizeof(((phx_vcn_msg::MessageDynamicDpb*)0)->dpbAddrHi), sizeof(((rvcn_dec_message_dynamic_dpb_t2_t*)0)->dpbAddrHi))
    X(SIZE_MESSAGEAVC, sizeof(phx_vcn_msg::MessageAvc), sizeof(rvcn_dec_message_avc_t))
    X(OFF_MESSAGEAVC_PROFILE, offsetof(phx_vcn_msg::MessageAvc, profile), offsetof(rvcn_dec_message_avc_t, profile))
    X(OFF_MESSAGEAVC_LEVEL, offsetof(phx_vcn_msg::MessageAvc, level), offsetof(rvcn_dec_message_avc_t, level))
    X(OFF_MESSAGEAVC_SPS_INFO_FLAGS, offsetof(phx_vcn_msg::MessageAvc, spsInfoFlags), offsetof(rvcn_dec_message_avc_t, sps_info_flags))
    X(OFF_MESSAGEAVC_PPS_INFO_FLAGS, offsetof(phx_vcn_msg::MessageAvc, ppsInfoFlags), offsetof(rvcn_dec_message_avc_t, pps_info_flags))
    X(OFF_MESSAGEAVC_CHROMA_FORMAT, offsetof(phx_vcn_msg::MessageAvc, chromaFormat), offsetof(rvcn_dec_message_avc_t, chroma_format))
    X(OFF_MESSAGEAVC_BIT_DEPTH_LUMA_MINUS8, offsetof(phx_vcn_msg::MessageAvc, bitDepthLumaMinus8), offsetof(rvcn_dec_message_avc_t, bit_depth_luma_minus8))
    X(OFF_MESSAGEAVC_BIT_DEPTH_CHROMA_MINUS8, offsetof(phx_vcn_msg::MessageAvc, bitDepthChromaMinus8), offsetof(rvcn_dec_message_avc_t, bit_depth_chroma_minus8))
    X(OFF_MESSAGEAVC_LOG2_MAX_FRAME_NUM_MINUS4, offsetof(phx_vcn_msg::MessageAvc, log2MaxFrameNumMinus4), offsetof(rvcn_dec_message_avc_t, log2_max_frame_num_minus4))
    X(OFF_MESSAGEAVC_PIC_ORDER_CNT_TYPE, offsetof(phx_vcn_msg::MessageAvc, picOrderCntType), offsetof(rvcn_dec_message_avc_t, pic_order_cnt_type))
    X(OFF_MESSAGEAVC_LOG2_MAX_PIC_ORDER_CNT_LSB_MINUS4, offsetof(phx_vcn_msg::MessageAvc, log2MaxPicOrderCntLsbMinus4), offsetof(rvcn_dec_message_avc_t, log2_max_pic_order_cnt_lsb_minus4))
    X(OFF_MESSAGEAVC_NUM_REF_FRAMES, offsetof(phx_vcn_msg::MessageAvc, numRefFrames), offsetof(rvcn_dec_message_avc_t, num_ref_frames))
    X(OFF_MESSAGEAVC_RESERVED_8BIT, offsetof(phx_vcn_msg::MessageAvc, reserved8bit), offsetof(rvcn_dec_message_avc_t, reserved_8bit))
    X(OFF_MESSAGEAVC_PIC_INIT_QP_MINUS26, offsetof(phx_vcn_msg::MessageAvc, picInitQpMinus26), offsetof(rvcn_dec_message_avc_t, pic_init_qp_minus26))
    X(OFF_MESSAGEAVC_PIC_INIT_QS_MINUS26, offsetof(phx_vcn_msg::MessageAvc, picInitQsMinus26), offsetof(rvcn_dec_message_avc_t, pic_init_qs_minus26))
    X(OFF_MESSAGEAVC_CHROMA_QP_INDEX_OFFSET, offsetof(phx_vcn_msg::MessageAvc, chromaQpIndexOffset), offsetof(rvcn_dec_message_avc_t, chroma_qp_index_offset))
    X(OFF_MESSAGEAVC_SECOND_CHROMA_QP_INDEX_OFFSET, offsetof(phx_vcn_msg::MessageAvc, secondChromaQpIndexOffset), offsetof(rvcn_dec_message_avc_t, second_chroma_qp_index_offset))
    X(OFF_MESSAGEAVC_NUM_SLICE_GROUPS_MINUS1, offsetof(phx_vcn_msg::MessageAvc, numSliceGroupsMinus1), offsetof(rvcn_dec_message_avc_t, num_slice_groups_minus1))
    X(OFF_MESSAGEAVC_SLICE_GROUP_MAP_TYPE, offsetof(phx_vcn_msg::MessageAvc, sliceGroupMapType), offsetof(rvcn_dec_message_avc_t, slice_group_map_type))
    X(OFF_MESSAGEAVC_NUM_REF_IDX_L0_ACTIVE_MINUS1, offsetof(phx_vcn_msg::MessageAvc, numRefIdxL0ActiveMinus1), offsetof(rvcn_dec_message_avc_t, num_ref_idx_l0_active_minus1))
    X(OFF_MESSAGEAVC_NUM_REF_IDX_L1_ACTIVE_MINUS1, offsetof(phx_vcn_msg::MessageAvc, numRefIdxL1ActiveMinus1), offsetof(rvcn_dec_message_avc_t, num_ref_idx_l1_active_minus1))
    X(OFF_MESSAGEAVC_SLICE_GROUP_CHANGE_RATE_MINUS1, offsetof(phx_vcn_msg::MessageAvc, sliceGroupChangeRateMinus1), offsetof(rvcn_dec_message_avc_t, slice_group_change_rate_minus1))
    X(OFF_MESSAGEAVC_RESERVED_16BIT_1, offsetof(phx_vcn_msg::MessageAvc, reserved16bit1), offsetof(rvcn_dec_message_avc_t, reserved_16bit_1))
    X(OFF_MESSAGEAVC_SCALING_LIST_4X4_FIRST, offsetof(phx_vcn_msg::MessageAvc, scalingList4x4[0]), offsetof(rvcn_dec_message_avc_t, scaling_list_4x4[0]))
    X(SZARR_MESSAGEAVC_SCALING_LIST_4X4, sizeof(((phx_vcn_msg::MessageAvc*)0)->scalingList4x4), sizeof(((rvcn_dec_message_avc_t*)0)->scaling_list_4x4))
    X(OFF_MESSAGEAVC_SCALING_LIST_8X8_FIRST, offsetof(phx_vcn_msg::MessageAvc, scalingList8x8[0]), offsetof(rvcn_dec_message_avc_t, scaling_list_8x8[0]))
    X(SZARR_MESSAGEAVC_SCALING_LIST_8X8, sizeof(((phx_vcn_msg::MessageAvc*)0)->scalingList8x8), sizeof(((rvcn_dec_message_avc_t*)0)->scaling_list_8x8))
    X(OFF_MESSAGEAVC_FRAME_NUM, offsetof(phx_vcn_msg::MessageAvc, frameNum), offsetof(rvcn_dec_message_avc_t, frame_num))
    X(OFF_MESSAGEAVC_FRAME_NUM_LIST_FIRST, offsetof(phx_vcn_msg::MessageAvc, frameNumList[0]), offsetof(rvcn_dec_message_avc_t, frame_num_list[0]))
    X(SZARR_MESSAGEAVC_FRAME_NUM_LIST, sizeof(((phx_vcn_msg::MessageAvc*)0)->frameNumList), sizeof(((rvcn_dec_message_avc_t*)0)->frame_num_list))
    X(OFF_MESSAGEAVC_CURR_FIELD_ORDER_CNT_LIST_FIRST, offsetof(phx_vcn_msg::MessageAvc, currFieldOrderCntList[0]), offsetof(rvcn_dec_message_avc_t, curr_field_order_cnt_list[0]))
    X(SZARR_MESSAGEAVC_CURR_FIELD_ORDER_CNT_LIST, sizeof(((phx_vcn_msg::MessageAvc*)0)->currFieldOrderCntList), sizeof(((rvcn_dec_message_avc_t*)0)->curr_field_order_cnt_list))
    X(OFF_MESSAGEAVC_FIELD_ORDER_CNT_LIST_FIRST, offsetof(phx_vcn_msg::MessageAvc, fieldOrderCntList[0]), offsetof(rvcn_dec_message_avc_t, field_order_cnt_list[0]))
    X(SZARR_MESSAGEAVC_FIELD_ORDER_CNT_LIST, sizeof(((phx_vcn_msg::MessageAvc*)0)->fieldOrderCntList), sizeof(((rvcn_dec_message_avc_t*)0)->field_order_cnt_list))
    X(OFF_MESSAGEAVC_DECODED_PIC_IDX, offsetof(phx_vcn_msg::MessageAvc, decodedPicIdx), offsetof(rvcn_dec_message_avc_t, decoded_pic_idx))
    X(OFF_MESSAGEAVC_CURR_PIC_REF_FRAME_NUM, offsetof(phx_vcn_msg::MessageAvc, currPicRefFrameNum), offsetof(rvcn_dec_message_avc_t, curr_pic_ref_frame_num))
    X(OFF_MESSAGEAVC_REF_FRAME_LIST_FIRST, offsetof(phx_vcn_msg::MessageAvc, refFrameList[0]), offsetof(rvcn_dec_message_avc_t, ref_frame_list[0]))
    X(SZARR_MESSAGEAVC_REF_FRAME_LIST, sizeof(((phx_vcn_msg::MessageAvc*)0)->refFrameList), sizeof(((rvcn_dec_message_avc_t*)0)->ref_frame_list))
    X(OFF_MESSAGEAVC_RESERVED_FIRST, offsetof(phx_vcn_msg::MessageAvc, reserved[0]), offsetof(rvcn_dec_message_avc_t, reserved[0]))
    X(SZARR_MESSAGEAVC_RESERVED, sizeof(((phx_vcn_msg::MessageAvc*)0)->reserved), sizeof(((rvcn_dec_message_avc_t*)0)->reserved))
    X(OFF_MESSAGEAVC_NUMVIEWS, offsetof(phx_vcn_msg::MessageAvc, mvc.numViews), offsetof(rvcn_dec_message_avc_t, mvc.numViews))
    X(OFF_MESSAGEAVC_VIEWID0, offsetof(phx_vcn_msg::MessageAvc, mvc.viewId0), offsetof(rvcn_dec_message_avc_t, mvc.viewId0))
    X(OFF_MESSAGEAVC_MVCELEMENTS_FIRST, offsetof(phx_vcn_msg::MessageAvc, mvc.mvcElements[0]), offsetof(rvcn_dec_message_avc_t, mvc.mvcElements[0]))
    X(SZARR_MESSAGEAVC_MVCELEMENTS, sizeof(((phx_vcn_msg::MessageAvc*)0)->mvc.mvcElements), sizeof(((rvcn_dec_message_avc_t*)0)->mvc.mvcElements))
    X(OFF_MESSAGEAVC_MVC_ANON, offsetof(phx_vcn_msg::MessageAvc, mvc), offsetof(rvcn_dec_message_avc_t, mvc))
    X(OFF_MESSAGEAVC_NON_EXISTING_FRAME_FLAGS, offsetof(phx_vcn_msg::MessageAvc, nonExistingFrameFlags), offsetof(rvcn_dec_message_avc_t, non_existing_frame_flags))
    X(OFF_MESSAGEAVC_USED_FOR_REFERENCE_FLAGS, offsetof(phx_vcn_msg::MessageAvc, usedForReferenceFlags), offsetof(rvcn_dec_message_avc_t, used_for_reference_flags))
    X(SIZE_MESSAGEHEVC, sizeof(phx_vcn_msg::MessageHevc), sizeof(rvcn_dec_message_hevc_t))
    X(OFF_MESSAGEHEVC_SPS_INFO_FLAGS, offsetof(phx_vcn_msg::MessageHevc, spsInfoFlags), offsetof(rvcn_dec_message_hevc_t, sps_info_flags))
    X(OFF_MESSAGEHEVC_PPS_INFO_FLAGS, offsetof(phx_vcn_msg::MessageHevc, ppsInfoFlags), offsetof(rvcn_dec_message_hevc_t, pps_info_flags))
    X(OFF_MESSAGEHEVC_CHROMA_FORMAT, offsetof(phx_vcn_msg::MessageHevc, chromaFormat), offsetof(rvcn_dec_message_hevc_t, chroma_format))
    X(OFF_MESSAGEHEVC_BIT_DEPTH_LUMA_MINUS8, offsetof(phx_vcn_msg::MessageHevc, bitDepthLumaMinus8), offsetof(rvcn_dec_message_hevc_t, bit_depth_luma_minus8))
    X(OFF_MESSAGEHEVC_BIT_DEPTH_CHROMA_MINUS8, offsetof(phx_vcn_msg::MessageHevc, bitDepthChromaMinus8), offsetof(rvcn_dec_message_hevc_t, bit_depth_chroma_minus8))
    X(OFF_MESSAGEHEVC_LOG2_MAX_PIC_ORDER_CNT_LSB_MINUS4, offsetof(phx_vcn_msg::MessageHevc, log2MaxPicOrderCntLsbMinus4), offsetof(rvcn_dec_message_hevc_t, log2_max_pic_order_cnt_lsb_minus4))
    X(OFF_MESSAGEHEVC_SPS_MAX_DEC_PIC_BUFFERING_MINUS1, offsetof(phx_vcn_msg::MessageHevc, spsMaxDecPicBufferingMinus1), offsetof(rvcn_dec_message_hevc_t, sps_max_dec_pic_buffering_minus1))
    X(OFF_MESSAGEHEVC_LOG2_MIN_LUMA_CODING_BLOCK_SIZE_MINUS3, offsetof(phx_vcn_msg::MessageHevc, log2MinLumaCodingBlockSizeMinus3), offsetof(rvcn_dec_message_hevc_t, log2_min_luma_coding_block_size_minus3))
    X(OFF_MESSAGEHEVC_LOG2_DIFF_MAX_MIN_LUMA_CODING_BLOCK_SIZE, offsetof(phx_vcn_msg::MessageHevc, log2DiffMaxMinLumaCodingBlockSize), offsetof(rvcn_dec_message_hevc_t, log2_diff_max_min_luma_coding_block_size))
    X(OFF_MESSAGEHEVC_LOG2_MIN_TRANSFORM_BLOCK_SIZE_MINUS2, offsetof(phx_vcn_msg::MessageHevc, log2MinTransformBlockSizeMinus2), offsetof(rvcn_dec_message_hevc_t, log2_min_transform_block_size_minus2))
    X(OFF_MESSAGEHEVC_LOG2_DIFF_MAX_MIN_TRANSFORM_BLOCK_SIZE, offsetof(phx_vcn_msg::MessageHevc, log2DiffMaxMinTransformBlockSize), offsetof(rvcn_dec_message_hevc_t, log2_diff_max_min_transform_block_size))
    X(OFF_MESSAGEHEVC_MAX_TRANSFORM_HIERARCHY_DEPTH_INTER, offsetof(phx_vcn_msg::MessageHevc, maxTransformHierarchyDepthInter), offsetof(rvcn_dec_message_hevc_t, max_transform_hierarchy_depth_inter))
    X(OFF_MESSAGEHEVC_MAX_TRANSFORM_HIERARCHY_DEPTH_INTRA, offsetof(phx_vcn_msg::MessageHevc, maxTransformHierarchyDepthIntra), offsetof(rvcn_dec_message_hevc_t, max_transform_hierarchy_depth_intra))
    X(OFF_MESSAGEHEVC_PCM_SAMPLE_BIT_DEPTH_LUMA_MINUS1, offsetof(phx_vcn_msg::MessageHevc, pcmSampleBitDepthLumaMinus1), offsetof(rvcn_dec_message_hevc_t, pcm_sample_bit_depth_luma_minus1))
    X(OFF_MESSAGEHEVC_PCM_SAMPLE_BIT_DEPTH_CHROMA_MINUS1, offsetof(phx_vcn_msg::MessageHevc, pcmSampleBitDepthChromaMinus1), offsetof(rvcn_dec_message_hevc_t, pcm_sample_bit_depth_chroma_minus1))
    X(OFF_MESSAGEHEVC_LOG2_MIN_PCM_LUMA_CODING_BLOCK_SIZE_MINUS3, offsetof(phx_vcn_msg::MessageHevc, log2MinPcmLumaCodingBlockSizeMinus3), offsetof(rvcn_dec_message_hevc_t, log2_min_pcm_luma_coding_block_size_minus3))
    X(OFF_MESSAGEHEVC_LOG2_DIFF_MAX_MIN_PCM_LUMA_CODING_BLOCK_SIZE, offsetof(phx_vcn_msg::MessageHevc, log2DiffMaxMinPcmLumaCodingBlockSize), offsetof(rvcn_dec_message_hevc_t, log2_diff_max_min_pcm_luma_coding_block_size))
    X(OFF_MESSAGEHEVC_NUM_EXTRA_SLICE_HEADER_BITS, offsetof(phx_vcn_msg::MessageHevc, numExtraSliceHeaderBits), offsetof(rvcn_dec_message_hevc_t, num_extra_slice_header_bits))
    X(OFF_MESSAGEHEVC_NUM_SHORT_TERM_REF_PIC_SETS, offsetof(phx_vcn_msg::MessageHevc, numShortTermRefPicSets), offsetof(rvcn_dec_message_hevc_t, num_short_term_ref_pic_sets))
    X(OFF_MESSAGEHEVC_NUM_LONG_TERM_REF_PIC_SPS, offsetof(phx_vcn_msg::MessageHevc, numLongTermRefPicSps), offsetof(rvcn_dec_message_hevc_t, num_long_term_ref_pic_sps))
    X(OFF_MESSAGEHEVC_NUM_REF_IDX_L0_DEFAULT_ACTIVE_MINUS1, offsetof(phx_vcn_msg::MessageHevc, numRefIdxL0DefaultActiveMinus1), offsetof(rvcn_dec_message_hevc_t, num_ref_idx_l0_default_active_minus1))
    X(OFF_MESSAGEHEVC_NUM_REF_IDX_L1_DEFAULT_ACTIVE_MINUS1, offsetof(phx_vcn_msg::MessageHevc, numRefIdxL1DefaultActiveMinus1), offsetof(rvcn_dec_message_hevc_t, num_ref_idx_l1_default_active_minus1))
    X(OFF_MESSAGEHEVC_PPS_CB_QP_OFFSET, offsetof(phx_vcn_msg::MessageHevc, ppsCbQpOffset), offsetof(rvcn_dec_message_hevc_t, pps_cb_qp_offset))
    X(OFF_MESSAGEHEVC_PPS_CR_QP_OFFSET, offsetof(phx_vcn_msg::MessageHevc, ppsCrQpOffset), offsetof(rvcn_dec_message_hevc_t, pps_cr_qp_offset))
    X(OFF_MESSAGEHEVC_PPS_BETA_OFFSET_DIV2, offsetof(phx_vcn_msg::MessageHevc, ppsBetaOffsetDiv2), offsetof(rvcn_dec_message_hevc_t, pps_beta_offset_div2))
    X(OFF_MESSAGEHEVC_PPS_TC_OFFSET_DIV2, offsetof(phx_vcn_msg::MessageHevc, ppsTcOffsetDiv2), offsetof(rvcn_dec_message_hevc_t, pps_tc_offset_div2))
    X(OFF_MESSAGEHEVC_DIFF_CU_QP_DELTA_DEPTH, offsetof(phx_vcn_msg::MessageHevc, diffCuQpDeltaDepth), offsetof(rvcn_dec_message_hevc_t, diff_cu_qp_delta_depth))
    X(OFF_MESSAGEHEVC_NUM_TILE_COLUMNS_MINUS1, offsetof(phx_vcn_msg::MessageHevc, numTileColumnsMinus1), offsetof(rvcn_dec_message_hevc_t, num_tile_columns_minus1))
    X(OFF_MESSAGEHEVC_NUM_TILE_ROWS_MINUS1, offsetof(phx_vcn_msg::MessageHevc, numTileRowsMinus1), offsetof(rvcn_dec_message_hevc_t, num_tile_rows_minus1))
    X(OFF_MESSAGEHEVC_LOG2_PARALLEL_MERGE_LEVEL_MINUS2, offsetof(phx_vcn_msg::MessageHevc, log2ParallelMergeLevelMinus2), offsetof(rvcn_dec_message_hevc_t, log2_parallel_merge_level_minus2))
    X(OFF_MESSAGEHEVC_COLUMN_WIDTH_MINUS1_FIRST, offsetof(phx_vcn_msg::MessageHevc, columnWidthMinus1[0]), offsetof(rvcn_dec_message_hevc_t, column_width_minus1[0]))
    X(SZARR_MESSAGEHEVC_COLUMN_WIDTH_MINUS1, sizeof(((phx_vcn_msg::MessageHevc*)0)->columnWidthMinus1), sizeof(((rvcn_dec_message_hevc_t*)0)->column_width_minus1))
    X(OFF_MESSAGEHEVC_ROW_HEIGHT_MINUS1_FIRST, offsetof(phx_vcn_msg::MessageHevc, rowHeightMinus1[0]), offsetof(rvcn_dec_message_hevc_t, row_height_minus1[0]))
    X(SZARR_MESSAGEHEVC_ROW_HEIGHT_MINUS1, sizeof(((phx_vcn_msg::MessageHevc*)0)->rowHeightMinus1), sizeof(((rvcn_dec_message_hevc_t*)0)->row_height_minus1))
    X(OFF_MESSAGEHEVC_INIT_QP_MINUS26, offsetof(phx_vcn_msg::MessageHevc, initQpMinus26), offsetof(rvcn_dec_message_hevc_t, init_qp_minus26))
    X(OFF_MESSAGEHEVC_NUM_DELTA_POCS_REF_RPS_IDX, offsetof(phx_vcn_msg::MessageHevc, numDeltaPocsRefRpsIdx), offsetof(rvcn_dec_message_hevc_t, num_delta_pocs_ref_rps_idx))
    X(OFF_MESSAGEHEVC_CURR_IDX, offsetof(phx_vcn_msg::MessageHevc, currIdx), offsetof(rvcn_dec_message_hevc_t, curr_idx))
    X(OFF_MESSAGEHEVC_RESERVED_FIRST, offsetof(phx_vcn_msg::MessageHevc, reserved[0]), offsetof(rvcn_dec_message_hevc_t, reserved[0]))
    X(SZARR_MESSAGEHEVC_RESERVED, sizeof(((phx_vcn_msg::MessageHevc*)0)->reserved), sizeof(((rvcn_dec_message_hevc_t*)0)->reserved))
    X(OFF_MESSAGEHEVC_CURR_POC, offsetof(phx_vcn_msg::MessageHevc, currPoc), offsetof(rvcn_dec_message_hevc_t, curr_poc))
    X(OFF_MESSAGEHEVC_REF_PIC_LIST_FIRST, offsetof(phx_vcn_msg::MessageHevc, refPicList[0]), offsetof(rvcn_dec_message_hevc_t, ref_pic_list[0]))
    X(SZARR_MESSAGEHEVC_REF_PIC_LIST, sizeof(((phx_vcn_msg::MessageHevc*)0)->refPicList), sizeof(((rvcn_dec_message_hevc_t*)0)->ref_pic_list))
    X(OFF_MESSAGEHEVC_POC_LIST_FIRST, offsetof(phx_vcn_msg::MessageHevc, pocList[0]), offsetof(rvcn_dec_message_hevc_t, poc_list[0]))
    X(SZARR_MESSAGEHEVC_POC_LIST, sizeof(((phx_vcn_msg::MessageHevc*)0)->pocList), sizeof(((rvcn_dec_message_hevc_t*)0)->poc_list))
    X(OFF_MESSAGEHEVC_REF_PIC_SET_ST_CURR_BEFORE_FIRST, offsetof(phx_vcn_msg::MessageHevc, refPicSetStCurrBefore[0]), offsetof(rvcn_dec_message_hevc_t, ref_pic_set_st_curr_before[0]))
    X(SZARR_MESSAGEHEVC_REF_PIC_SET_ST_CURR_BEFORE, sizeof(((phx_vcn_msg::MessageHevc*)0)->refPicSetStCurrBefore), sizeof(((rvcn_dec_message_hevc_t*)0)->ref_pic_set_st_curr_before))
    X(OFF_MESSAGEHEVC_REF_PIC_SET_ST_CURR_AFTER_FIRST, offsetof(phx_vcn_msg::MessageHevc, refPicSetStCurrAfter[0]), offsetof(rvcn_dec_message_hevc_t, ref_pic_set_st_curr_after[0]))
    X(SZARR_MESSAGEHEVC_REF_PIC_SET_ST_CURR_AFTER, sizeof(((phx_vcn_msg::MessageHevc*)0)->refPicSetStCurrAfter), sizeof(((rvcn_dec_message_hevc_t*)0)->ref_pic_set_st_curr_after))
    X(OFF_MESSAGEHEVC_REF_PIC_SET_LT_CURR_FIRST, offsetof(phx_vcn_msg::MessageHevc, refPicSetLtCurr[0]), offsetof(rvcn_dec_message_hevc_t, ref_pic_set_lt_curr[0]))
    X(SZARR_MESSAGEHEVC_REF_PIC_SET_LT_CURR, sizeof(((phx_vcn_msg::MessageHevc*)0)->refPicSetLtCurr), sizeof(((rvcn_dec_message_hevc_t*)0)->ref_pic_set_lt_curr))
    X(OFF_MESSAGEHEVC_UCSCALINGLISTDCCOEFSIZEID2_FIRST, offsetof(phx_vcn_msg::MessageHevc, ucScalingListDCCoefSizeID2[0]), offsetof(rvcn_dec_message_hevc_t, ucScalingListDCCoefSizeID2[0]))
    X(SZARR_MESSAGEHEVC_UCSCALINGLISTDCCOEFSIZEID2, sizeof(((phx_vcn_msg::MessageHevc*)0)->ucScalingListDCCoefSizeID2), sizeof(((rvcn_dec_message_hevc_t*)0)->ucScalingListDCCoefSizeID2))
    X(OFF_MESSAGEHEVC_UCSCALINGLISTDCCOEFSIZEID3_FIRST, offsetof(phx_vcn_msg::MessageHevc, ucScalingListDCCoefSizeID3[0]), offsetof(rvcn_dec_message_hevc_t, ucScalingListDCCoefSizeID3[0]))
    X(SZARR_MESSAGEHEVC_UCSCALINGLISTDCCOEFSIZEID3, sizeof(((phx_vcn_msg::MessageHevc*)0)->ucScalingListDCCoefSizeID3), sizeof(((rvcn_dec_message_hevc_t*)0)->ucScalingListDCCoefSizeID3))
    X(OFF_MESSAGEHEVC_HIGHESTTID, offsetof(phx_vcn_msg::MessageHevc, highestTid), offsetof(rvcn_dec_message_hevc_t, highestTid))
    X(OFF_MESSAGEHEVC_ISNONREF, offsetof(phx_vcn_msg::MessageHevc, isNonRef), offsetof(rvcn_dec_message_hevc_t, isNonRef))
    X(OFF_MESSAGEHEVC_P010_MODE, offsetof(phx_vcn_msg::MessageHevc, p010Mode), offsetof(rvcn_dec_message_hevc_t, p010_mode))
    X(OFF_MESSAGEHEVC_MSB_MODE, offsetof(phx_vcn_msg::MessageHevc, msbMode), offsetof(rvcn_dec_message_hevc_t, msb_mode))
    X(OFF_MESSAGEHEVC_LUMA_10TO8, offsetof(phx_vcn_msg::MessageHevc, luma10to8), offsetof(rvcn_dec_message_hevc_t, luma_10to8))
    X(OFF_MESSAGEHEVC_CHROMA_10TO8, offsetof(phx_vcn_msg::MessageHevc, chroma10to8), offsetof(rvcn_dec_message_hevc_t, chroma_10to8))
    X(OFF_MESSAGEHEVC_HEVC_RESERVED_FIRST, offsetof(phx_vcn_msg::MessageHevc, hevcReserved[0]), offsetof(rvcn_dec_message_hevc_t, hevc_reserved[0]))
    X(SZARR_MESSAGEHEVC_HEVC_RESERVED, sizeof(((phx_vcn_msg::MessageHevc*)0)->hevcReserved), sizeof(((rvcn_dec_message_hevc_t*)0)->hevc_reserved))
    X(OFF_MESSAGEHEVC_DIRECT_REFLIST_FIRST, offsetof(phx_vcn_msg::MessageHevc, directReflist[0]), offsetof(rvcn_dec_message_hevc_t, direct_reflist[0]))
    X(SZARR_MESSAGEHEVC_DIRECT_REFLIST, sizeof(((phx_vcn_msg::MessageHevc*)0)->directReflist), sizeof(((rvcn_dec_message_hevc_t*)0)->direct_reflist))
    X(OFF_MESSAGEHEVC_ST_RPS_BITS, offsetof(phx_vcn_msg::MessageHevc, stRpsBits), offsetof(rvcn_dec_message_hevc_t, st_rps_bits))
    X(OFF_MESSAGEHEVC_RESERVED_1_FIRST, offsetof(phx_vcn_msg::MessageHevc, reserved1[0]), offsetof(rvcn_dec_message_hevc_t, reserved_1[0]))
    X(SZARR_MESSAGEHEVC_RESERVED_1, sizeof(((phx_vcn_msg::MessageHevc*)0)->reserved1), sizeof(((rvcn_dec_message_hevc_t*)0)->reserved_1))
    X(SIZE_FEATUREINDEX, sizeof(phx_vcn_msg::FeatureIndex), sizeof(rvcn_dec_feature_index_t))
    X(OFF_FEATUREINDEX_FEATURE_ID, offsetof(phx_vcn_msg::FeatureIndex, featureId), offsetof(rvcn_dec_feature_index_t, feature_id))
    X(OFF_FEATUREINDEX_OFFSET, offsetof(phx_vcn_msg::FeatureIndex, offset), offsetof(rvcn_dec_feature_index_t, offset))
    X(OFF_FEATUREINDEX_SIZE, offsetof(phx_vcn_msg::FeatureIndex, size), offsetof(rvcn_dec_feature_index_t, size))
    X(OFF_FEATUREINDEX_FILLED, offsetof(phx_vcn_msg::FeatureIndex, filled), offsetof(rvcn_dec_feature_index_t, filled))
    X(SIZE_FEEDBACKHEADER, sizeof(phx_vcn_msg::FeedbackHeader), sizeof(rvcn_dec_feedback_header_t))
    X(OFF_FEEDBACKHEADER_HEADER_SIZE, offsetof(phx_vcn_msg::FeedbackHeader, headerSize), offsetof(rvcn_dec_feedback_header_t, header_size))
    X(OFF_FEEDBACKHEADER_TOTAL_SIZE, offsetof(phx_vcn_msg::FeedbackHeader, totalSize), offsetof(rvcn_dec_feedback_header_t, total_size))
    X(OFF_FEEDBACKHEADER_NUM_BUFFERS, offsetof(phx_vcn_msg::FeedbackHeader, numBuffers), offsetof(rvcn_dec_feedback_header_t, num_buffers))
    X(OFF_FEEDBACKHEADER_STATUS_REPORT_FEEDBACK_NUMBER, offsetof(phx_vcn_msg::FeedbackHeader, statusReportFeedbackNumber), offsetof(rvcn_dec_feedback_header_t, status_report_feedback_number))
    X(OFF_FEEDBACKHEADER_STATUS, offsetof(phx_vcn_msg::FeedbackHeader, status), offsetof(rvcn_dec_feedback_header_t, status))
    X(OFF_FEEDBACKHEADER_VALUE, offsetof(phx_vcn_msg::FeedbackHeader, value), offsetof(rvcn_dec_feedback_header_t, value))
    X(OFF_FEEDBACKHEADER_ERRORBITS, offsetof(phx_vcn_msg::FeedbackHeader, errorBits), offsetof(rvcn_dec_feedback_header_t, errorBits))
    X(OFF_FEEDBACKHEADER_INDEX_FIRST, offsetof(phx_vcn_msg::FeedbackHeader, index[0]), offsetof(rvcn_dec_feedback_header_t, index[0]))
    X(SZARR_FEEDBACKHEADER_INDEX, sizeof(((phx_vcn_msg::FeedbackHeader*)0)->index), sizeof(((rvcn_dec_feedback_header_t*)0)->index))
    X(SIZE_AVCITS, sizeof(phx_vcn_msg::AvcIts), sizeof(rvcn_dec_avc_its_t))
    X(OFF_AVCITS_SCALING_LIST_4X4_FIRST, offsetof(phx_vcn_msg::AvcIts, scalingList4x4[0]), offsetof(rvcn_dec_avc_its_t, scaling_list_4x4[0]))
    X(SZARR_AVCITS_SCALING_LIST_4X4, sizeof(((phx_vcn_msg::AvcIts*)0)->scalingList4x4), sizeof(((rvcn_dec_avc_its_t*)0)->scaling_list_4x4))
    X(OFF_AVCITS_SCALING_LIST_8X8_FIRST, offsetof(phx_vcn_msg::AvcIts, scalingList8x8[0]), offsetof(rvcn_dec_avc_its_t, scaling_list_8x8[0]))
    X(SZARR_AVCITS_SCALING_LIST_8X8, sizeof(((phx_vcn_msg::AvcIts*)0)->scalingList8x8), sizeof(((rvcn_dec_avc_its_t*)0)->scaling_list_8x8))
    X(SIZE_HEVCITS, sizeof(phx_vcn_msg::HevcIts), sizeof(rvcn_dec_hevc_its_t))
    X(OFF_HEVCITS_SCALING_LIST_4X4_FIRST, offsetof(phx_vcn_msg::HevcIts, scalingList4x4[0]), offsetof(rvcn_dec_hevc_its_t, scaling_list_4x4[0]))
    X(SZARR_HEVCITS_SCALING_LIST_4X4, sizeof(((phx_vcn_msg::HevcIts*)0)->scalingList4x4), sizeof(((rvcn_dec_hevc_its_t*)0)->scaling_list_4x4))
    X(OFF_HEVCITS_SCALING_LIST_8X8_FIRST, offsetof(phx_vcn_msg::HevcIts, scalingList8x8[0]), offsetof(rvcn_dec_hevc_its_t, scaling_list_8x8[0]))
    X(SZARR_HEVCITS_SCALING_LIST_8X8, sizeof(((phx_vcn_msg::HevcIts*)0)->scalingList8x8), sizeof(((rvcn_dec_hevc_its_t*)0)->scaling_list_8x8))
    X(OFF_HEVCITS_SCALING_LIST_16X16_FIRST, offsetof(phx_vcn_msg::HevcIts, scalingList16x16[0]), offsetof(rvcn_dec_hevc_its_t, scaling_list_16x16[0]))
    X(SZARR_HEVCITS_SCALING_LIST_16X16, sizeof(((phx_vcn_msg::HevcIts*)0)->scalingList16x16), sizeof(((rvcn_dec_hevc_its_t*)0)->scaling_list_16x16))
    X(OFF_HEVCITS_SCALING_LIST_32X32_FIRST, offsetof(phx_vcn_msg::HevcIts, scalingList32x32[0]), offsetof(rvcn_dec_hevc_its_t, scaling_list_32x32[0]))
    X(SZARR_HEVCITS_SCALING_LIST_32X32, sizeof(((phx_vcn_msg::HevcIts*)0)->scalingList32x32), sizeof(((rvcn_dec_hevc_its_t*)0)->scaling_list_32x32))
    X(SIZE_MVCELEMENT, sizeof(phx_vcn_msg::MvcElement), sizeof(radeon_mvcElement_t))
    X(OFF_MVCELEMENT_VIEWORDERINDEX, offsetof(phx_vcn_msg::MvcElement, viewOrderIndex), offsetof(radeon_mvcElement_t, viewOrderIndex))
    X(OFF_MVCELEMENT_VIEWID, offsetof(phx_vcn_msg::MvcElement, viewId), offsetof(radeon_mvcElement_t, viewId))
    X(OFF_MVCELEMENT_NUMOFANCHORREFSINL0, offsetof(phx_vcn_msg::MvcElement, numOfAnchorRefsInL0), offsetof(radeon_mvcElement_t, numOfAnchorRefsInL0))
    X(OFF_MVCELEMENT_VIEWIDOFANCHORREFSINL0_FIRST, offsetof(phx_vcn_msg::MvcElement, viewIdOfAnchorRefsInL0[0]), offsetof(radeon_mvcElement_t, viewIdOfAnchorRefsInL0[0]))
    X(SZARR_MVCELEMENT_VIEWIDOFANCHORREFSINL0, sizeof(((phx_vcn_msg::MvcElement*)0)->viewIdOfAnchorRefsInL0), sizeof(((radeon_mvcElement_t*)0)->viewIdOfAnchorRefsInL0))
    X(OFF_MVCELEMENT_NUMOFANCHORREFSINL1, offsetof(phx_vcn_msg::MvcElement, numOfAnchorRefsInL1), offsetof(radeon_mvcElement_t, numOfAnchorRefsInL1))
    X(OFF_MVCELEMENT_VIEWIDOFANCHORREFSINL1_FIRST, offsetof(phx_vcn_msg::MvcElement, viewIdOfAnchorRefsInL1[0]), offsetof(radeon_mvcElement_t, viewIdOfAnchorRefsInL1[0]))
    X(SZARR_MVCELEMENT_VIEWIDOFANCHORREFSINL1, sizeof(((phx_vcn_msg::MvcElement*)0)->viewIdOfAnchorRefsInL1), sizeof(((radeon_mvcElement_t*)0)->viewIdOfAnchorRefsInL1))
    X(OFF_MVCELEMENT_NUMOFNONANCHORREFSINL0, offsetof(phx_vcn_msg::MvcElement, numOfNonAnchorRefsInL0), offsetof(radeon_mvcElement_t, numOfNonAnchorRefsInL0))
    X(OFF_MVCELEMENT_VIEWIDOFNONANCHORREFSINL0_FIRST, offsetof(phx_vcn_msg::MvcElement, viewIdOfNonAnchorRefsInL0[0]), offsetof(radeon_mvcElement_t, viewIdOfNonAnchorRefsInL0[0]))
    X(SZARR_MVCELEMENT_VIEWIDOFNONANCHORREFSINL0, sizeof(((phx_vcn_msg::MvcElement*)0)->viewIdOfNonAnchorRefsInL0), sizeof(((radeon_mvcElement_t*)0)->viewIdOfNonAnchorRefsInL0))
    X(OFF_MVCELEMENT_NUMOFNONANCHORREFSINL1, offsetof(phx_vcn_msg::MvcElement, numOfNonAnchorRefsInL1), offsetof(radeon_mvcElement_t, numOfNonAnchorRefsInL1))
    X(OFF_MVCELEMENT_VIEWIDOFNONANCHORREFSINL1_FIRST, offsetof(phx_vcn_msg::MvcElement, viewIdOfNonAnchorRefsInL1[0]), offsetof(radeon_mvcElement_t, viewIdOfNonAnchorRefsInL1[0]))
    X(SZARR_MVCELEMENT_VIEWIDOFNONANCHORREFSINL1, sizeof(((phx_vcn_msg::MvcElement*)0)->viewIdOfNonAnchorRefsInL1), sizeof(((radeon_mvcElement_t*)0)->viewIdOfNonAnchorRefsInL1))

}

#undef X

// (our constant, Mesa macro)
#define C(ours, mesa) \
    do { \
        if ((ours) != (mesa)) { \
            printf("%s: ours 0x%x, mesa %s 0x%x\n", #ours, (unsigned)(ours), #mesa, (unsigned)(mesa)); \
            checks = -1; \
        } else { \
            checks++; \
        } \
    } while (0);

static void constants() {
    C(kEngineInfo, RADEON_VCN_ENGINE_INFO);
    C(kEngineInfoSize, RADEON_VCN_ENGINE_INFO_SIZE);
    C(kEngineTypeDecode, RADEON_VCN_ENGINE_TYPE_DECODE);
    C(kIbParamDecodeBuffer, RDECODE_IB_PARAM_DECODE_BUFFER);
    C(kIbParamDynamicRefList, RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER);
    C(kFlagMsgBuffer, RDECODE_CMDBUF_FLAGS_MSG_BUFFER);
    C(kFlagDpbBuffer, RDECODE_CMDBUF_FLAGS_DPB_BUFFER);
    C(kFlagBitstream, RDECODE_CMDBUF_FLAGS_BITSTREAM_BUFFER);
    C(kFlagDecodingTarget, RDECODE_CMDBUF_FLAGS_DECODING_TARGET_BUFFER);
    C(kFlagFeedback, RDECODE_CMDBUF_FLAGS_FEEDBACK_BUFFER);
    C(kFlagItScaling, RDECODE_CMDBUF_FLAGS_IT_SCALING_BUFFER);
    C(kFlagContext, RDECODE_CMDBUF_FLAGS_CONTEXT_BUFFER);
    C(kFlagSessionContext, RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER);
    C(kCmdMsgBuffer, RDECODE_CMD_MSG_BUFFER);
    C(kCmdDpbBuffer, RDECODE_CMD_DPB_BUFFER);
    C(kCmdDecodingTarget, RDECODE_CMD_DECODING_TARGET_BUFFER);
    C(kCmdFeedbackBuffer, RDECODE_CMD_FEEDBACK_BUFFER);
    C(kCmdSessionContext, RDECODE_CMD_SESSION_CONTEXT_BUFFER);
    C(kCmdBitstream, RDECODE_CMD_BITSTREAM_BUFFER);
    C(kCmdItScalingTable, RDECODE_CMD_IT_SCALING_TABLE_BUFFER);
    C(kCmdContextBuffer, RDECODE_CMD_CONTEXT_BUFFER);
    C(kMsgCreate, RDECODE_MSG_CREATE);
    C(kMsgDecode, RDECODE_MSG_DECODE);
    C(kMsgDestroy, RDECODE_MSG_DESTROY);
    C(kMessageCreate, RDECODE_MESSAGE_CREATE);
    C(kMessageDecode, RDECODE_MESSAGE_DECODE);
    C(kMessageAvc, RDECODE_MESSAGE_AVC);
    C(kMessageHevc, RDECODE_MESSAGE_HEVC);
    C(kMessageDynamicDpb, RDECODE_MESSAGE_DYNAMIC_DPB);
    C(kCodecH264Perf, RDECODE_CODEC_H264_PERF);
    C(kCodecH265, RDECODE_CODEC_H265);
    C(kAvcProfileBaseline, RDECODE_H264_PROFILE_BASELINE);
    C(kAvcProfileMain, RDECODE_H264_PROFILE_MAIN);
    C(kAvcProfileHigh, RDECODE_H264_PROFILE_HIGH);
    C(kAvcSpsDirect8x8InferenceShift, RDECODE_SPS_INFO_H264_DIRECT_8X8_INFERENCE_FLAG_SHIFT);
    C(kAvcSpsMbAdaptiveFrameFieldShift, RDECODE_SPS_INFO_H264_MB_ADAPTIVE_FRAME_FIELD_FLAG_SHIFT);
    C(kAvcSpsFrameMbsOnlyShift, RDECODE_SPS_INFO_H264_FRAME_MBS_ONLY_FLAG_SHIFT);
    C(kAvcSpsDeltaPicOrderAlwaysZeroShift, RDECODE_SPS_INFO_H264_DELTA_PIC_ORDER_ALWAYS_ZERO_FLAG_SHIFT);
    C(kAvcSpsGapsInFrameNumShift, RDECODE_SPS_INFO_H264_GAPS_IN_FRAME_NUM_VALUE_ALLOWED_FLAG_SHIFT);
    C(kAvcSpsExtensionSupportShift, RDECODE_SPS_INFO_H264_EXTENSION_SUPPORT_FLAG_SHIFT);
    C(kDecodeUseDynamicDpb, RDECODE_FLAGS_USE_DYNAMIC_DPB_MASK);
}

int main() {
    layout();
    constants();
    if (checks < 0) {
        printf("FAIL\n");
        return 1;
    }
    printf("test_phx_vcn_msg: %d constant/layout checks pass\n", checks);
    return 0;
}
