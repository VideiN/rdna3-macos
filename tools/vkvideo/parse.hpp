// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// Bitstream parsers for rdna3_vkvideo_test: H.264, H.265, AV1 and VP9 headers -> the Std structures of Vulkan Video, plus
// the decoded picture buffer bookkeeping (which picture sits in which slot). Written from the specifications (ITU-T H.264,
// H.265, AV1 and VP9 bitstream specs). They cover what the test clips use and stop with a message on anything else
// (interlace, scaling lists, frame number gaps, reference scaling, spatial layers) instead of decoding it wrongly.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#define DIE(...) do { printf("parse: " __VA_ARGS__); printf("\n"); exit(3); } while (0)
#define NEED(c, what) do { if (!(c)) DIE("unsupported: %s", what); } while (0)

using Bytes = std::vector<uint8_t>;

struct Bits {
	const uint8_t *p;
	size_t n, pos = 0;   // bits
	Bits(const uint8_t *d, size_t bytes) : p(d), n(bytes * 8) {}
	uint32_t u1() {
		if (pos >= n) DIE("read past the end of a header");
		const uint32_t v = (p[pos >> 3] >> (7 - (pos & 7))) & 1;
		pos++;
		return v;
	}
	uint32_t u(int c) {
		uint32_t v = 0;
		while (c--) v = v << 1 | u1();
		return v;
	}
	int32_t su(int c) {   // AV1 su(n): two's complement in n bits
		const int32_t v = (int32_t)u(c);
		return v & (1 << (c - 1)) ? v - (1 << c) : v;
	}
	uint32_t ue() {
		int z = 0;
		while (!u1())
			if (++z > 31) DIE("bad ue(v)");
		return z ? (1u << z) - 1 + u(z) : 0;
	}
	int32_t se() {
		const uint32_t k = ue();
		return k & 1 ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
	}
	void align() { pos = (pos + 7) & ~(size_t)7; }
	bool moreRbsp() const {
		size_t last = n;
		while (last > 0 && !((p[(last - 1) >> 3] >> (7 - ((last - 1) & 7))) & 1)) last--;
		return last > 0 && pos < last - 1;
	}
};

struct Ref {
	int slot = -1;
	VkVideoDecodeH264DpbSlotInfoKHR v4{};
	StdVideoDecodeH264ReferenceInfo s4{};
	VkVideoDecodeH265DpbSlotInfoKHR v5{};
	StdVideoDecodeH265ReferenceInfo s5{};
	VkVideoDecodeAV1DpbSlotInfoKHR v1{};
	StdVideoDecodeAV1ReferenceInfo s1{};
};

// One coded picture, ready for vkCmdDecodeVideoKHR. Heap allocated and never moved: the structures point at each other.
struct Pic {
	Bytes data;
	std::vector<uint32_t> offs, sizes;   // slices / tiles in data
	int w = 0, h = 0;                    // coded extent
	std::vector<Ref> refs;
	Ref setup;
	std::vector<int> out;                // the shown pictures this decode produces (none: a hidden reference)
	int tileBits = 0;                    // AV1: TileColsLog2 + TileRowsLog2
	long long order = 0;                 // H.26x: presentation sort key
	bool intra = false;

	StdVideoDecodeH264PictureInfo p4{};
	VkVideoDecodeH264PictureInfoKHR k4{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR};
	StdVideoDecodeH265PictureInfo p5{};
	VkVideoDecodeH265PictureInfoKHR k5{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR};
	StdVideoDecodeAV1PictureInfo p1{};
	VkVideoDecodeAV1PictureInfoKHR k1{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR};
	StdVideoAV1TileInfo ti{};
	StdVideoAV1Quantization qz{};
	StdVideoAV1Segmentation sg{};
	StdVideoAV1LoopFilter lf{};
	StdVideoAV1CDEF cd{};
	StdVideoAV1LoopRestoration lr{};
	StdVideoAV1GlobalMotion gm{};
	uint16_t colS[65]{}, rowS[65]{}, colW[64]{}, rowH[64]{};
	StdVideoDecodeVP9PictureInfo p9{};
	VkVideoDecodeVP9PictureInfoKHR k9{VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR};
	StdVideoVP9ColorConfig cc9{};
	StdVideoVP9LoopFilter lf9{};
	StdVideoVP9Segmentation sg9{};
	const void *info = nullptr;
	Pic() = default;
	Pic(const Pic &) = delete;
};

struct Stream {
	VkVideoCodecOperationFlagBitsKHR op{};
	int bits = 8, w = 0, h = 0;          // display size
	int cw = 0, ch = 0;                  // largest coded size
	int slots = 0;                       // DPB slots the session needs
	int shown = 0;
	std::vector<std::unique_ptr<Pic>> pics;
	std::vector<int> showList;           // per shown picture, in presentation order, the pics[] index
	StdVideoH264SequenceParameterSet sps4{};
	StdVideoH264PictureParameterSet pps4{};
	StdVideoH265VideoParameterSet vps5{};
	StdVideoH265SequenceParameterSet sps5{};
	StdVideoH265PictureParameterSet pps5{};
	StdVideoH265ProfileTierLevel ptl5{};
	StdVideoH265DecPicBufMgr dpb5{};
	std::vector<StdVideoH265ShortTermRefPicSet> rps5;
	StdVideoH265LongTermRefPicsSps lt5{};
	StdVideoAV1SequenceHeader seq1{};
	StdVideoAV1ColorConfig cc1{};
};

struct Nal { const uint8_t *p; size_t n; };

static std::vector<Nal> splitNals(const Bytes &f)
{
	std::vector<Nal> v;
	size_t start = 0;
	bool have = false;
	for (size_t i = 0; i + 2 < f.size(); i++)
		if (!f[i] && !f[i + 1] && f[i + 2] == 1) {
			if (have) v.push_back({&f[start], i - start});
			start = i + 3;
			have = true;
			i += 2;
		}
	if (have) v.push_back({&f[start], f.size() - start});
	for (auto &n : v)
		while (n.n && !n.p[n.n - 1]) n.n--;   // trailing zeros / the 4th start code byte
	return v;
}

static Bytes rbsp(const uint8_t *p, size_t n)
{
	Bytes o;
	o.reserve(n);
	for (size_t i = 0, z = 0; i < n; i++) {
		if (z >= 2 && p[i] == 3) {
			z = 0;
			continue;
		}
		o.push_back(p[i]);
		z = p[i] ? 0 : z + 1;
	}
	return o;
}

static void addSlice(Pic &pic, const Nal &n)
{
	pic.offs.push_back((uint32_t)pic.data.size());
	const uint8_t sc[3] = {0, 0, 1};
	pic.data.insert(pic.data.end(), sc, sc + 3);
	pic.data.insert(pic.data.end(), n.p, n.p + n.n);
}

static int freeSlot(uint32_t used, int max)
{
	for (int i = 0; i < max; i++)
		if (!(used >> i & 1)) return i;
	DIE("no free DPB slot");
}

// Presentation order of an H.26x clip: pictures sorted by (coded video sequence, POC)
static void orderPics(Stream &s)
{
	std::vector<int> ix(s.pics.size());
	for (size_t i = 0; i < ix.size(); i++) ix[i] = (int)i;
	std::sort(ix.begin(), ix.end(), [&](int a, int b) { return s.pics[(size_t)a]->order < s.pics[(size_t)b]->order; });
	s.shown = (int)ix.size();
	s.showList = ix;
}

// ---- H.264 -------------------------------------------------------------------------------------------------------------

static StdVideoH264LevelIdc level4(int v)
{
	static const int t[] = {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
	for (int i = 0; i < 19; i++)
		if (t[i] == v) return (StdVideoH264LevelIdc)i;
	DIE("H.264 level %d", v);
}

static void parseH264(const Bytes &f, Stream &s)
{
	s.op = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
	auto &sp = s.sps4;
	auto &pp = s.pps4;
	struct D { int slot, frameNum, poc[2]; bool lt; int ltIdx; };
	std::vector<D> dpb;
	long long epoch = -1;
	int prevMsb = 0, prevLsb = 0, prevNum = 0, prevNumOff = 0;
	Pic *cur = nullptr;
	for (const Nal &n : splitNals(f)) {
		const int type = n.p[0] & 31, refIdc = n.p[0] >> 5 & 3;
		const Bytes r = rbsp(n.p + 1, n.n - 1);
		Bits b(r.data(), r.size());
		if (type == 7) {
			sp = {};
			const int prof = (int)b.u(8);
			const uint32_t cs = b.u(8);
			sp.profile_idc = (StdVideoH264ProfileIdc)prof;
			sp.flags.constraint_set0_flag = cs >> 7 & 1;
			sp.flags.constraint_set1_flag = cs >> 6 & 1;
			sp.flags.constraint_set2_flag = cs >> 5 & 1;
			sp.flags.constraint_set3_flag = cs >> 4 & 1;
			sp.level_idc = level4((int)b.u(8));
			sp.seq_parameter_set_id = (uint8_t)b.ue();
			sp.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
			if (prof >= 100) {
				sp.chroma_format_idc = (StdVideoH264ChromaFormatIdc)b.ue();
				sp.bit_depth_luma_minus8 = (uint8_t)b.ue();
				sp.bit_depth_chroma_minus8 = (uint8_t)b.ue();
				sp.flags.qpprime_y_zero_transform_bypass_flag = b.u1();
				NEED(!b.u1(), "H.264 SPS scaling lists");
			}
			NEED(sp.chroma_format_idc == 1 && !sp.bit_depth_luma_minus8 && !sp.bit_depth_chroma_minus8, "H.264 other than 8-bit 4:2:0");
			sp.log2_max_frame_num_minus4 = (uint8_t)b.ue();
			sp.pic_order_cnt_type = (StdVideoH264PocType)b.ue();
			NEED(sp.pic_order_cnt_type != 1, "POC type 1");
			if (!sp.pic_order_cnt_type) sp.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)b.ue();
			sp.max_num_ref_frames = (uint8_t)b.ue();
			sp.flags.gaps_in_frame_num_value_allowed_flag = b.u1();
			sp.pic_width_in_mbs_minus1 = b.ue();
			sp.pic_height_in_map_units_minus1 = b.ue();
			sp.flags.frame_mbs_only_flag = b.u1();
			NEED(sp.flags.frame_mbs_only_flag, "interlace");
			sp.flags.direct_8x8_inference_flag = b.u1();
			s.w = s.cw = (int)(sp.pic_width_in_mbs_minus1 + 1) * 16;
			s.h = s.ch = (int)(sp.pic_height_in_map_units_minus1 + 1) * 16;
			if (b.u1()) {
				sp.flags.frame_cropping_flag = 1;
				sp.frame_crop_left_offset = b.ue();
				sp.frame_crop_right_offset = b.ue();
				sp.frame_crop_top_offset = b.ue();
				sp.frame_crop_bottom_offset = b.ue();
				NEED(!sp.frame_crop_left_offset && !sp.frame_crop_top_offset, "left / top crop");
				s.w -= 2 * (int)sp.frame_crop_right_offset;
				s.h -= 2 * (int)sp.frame_crop_bottom_offset;
			}
			s.slots = std::min(17, (int)sp.max_num_ref_frames + 1);
			continue;
		}
		if (type == 8) {
			pp = {};
			pp.pic_parameter_set_id = (uint8_t)b.ue();
			pp.seq_parameter_set_id = (uint8_t)b.ue();
			pp.flags.entropy_coding_mode_flag = b.u1();
			pp.flags.bottom_field_pic_order_in_frame_present_flag = b.u1();
			NEED(!b.ue(), "slice groups");
			pp.num_ref_idx_l0_default_active_minus1 = (uint8_t)b.ue();
			pp.num_ref_idx_l1_default_active_minus1 = (uint8_t)b.ue();
			pp.flags.weighted_pred_flag = b.u1();
			pp.weighted_bipred_idc = (StdVideoH264WeightedBipredIdc)b.u(2);
			pp.pic_init_qp_minus26 = (int8_t)b.se();
			pp.pic_init_qs_minus26 = (int8_t)b.se();
			pp.chroma_qp_index_offset = pp.second_chroma_qp_index_offset = (int8_t)b.se();
			pp.flags.deblocking_filter_control_present_flag = b.u1();
			pp.flags.constrained_intra_pred_flag = b.u1();
			pp.flags.redundant_pic_cnt_present_flag = b.u1();
			if (b.moreRbsp()) {
				pp.flags.transform_8x8_mode_flag = b.u1();
				NEED(!b.u1(), "H.264 PPS scaling lists");
				pp.second_chroma_qp_index_offset = (int8_t)b.se();
			}
			continue;
		}
		if (type != 1 && type != 5) {
			NEED(type != 2 && type != 3 && type != 4, "data partitioning");
			continue;
		}
		const bool first = b.ue() == 0;
		if (!first) {
			if (!cur) DIE("slice without a first slice");
			addSlice(*cur, n);
			continue;
		}
		const bool idr = type == 5;
		const int st = (int)b.ue() % 5;
		NEED(st <= 2, "SP / SI slices");
		if (b.ue() != pp.pic_parameter_set_id) DIE("slice names another PPS");
		const int maxNum = 16 << sp.log2_max_frame_num_minus4;
		const int frameNum = (int)b.u(sp.log2_max_frame_num_minus4 + 4);
		const int idrId = idr ? (int)b.ue() : 0;
		int poc[2] = {0, 0}, lsb = 0, dBot = 0;
		if (!sp.pic_order_cnt_type) {
			lsb = (int)b.u(sp.log2_max_pic_order_cnt_lsb_minus4 + 4);
			if (pp.flags.bottom_field_pic_order_in_frame_present_flag) dBot = b.se();
		}
		if (pp.flags.redundant_pic_cnt_present_flag) b.ue();
		if (st == 1) b.u1();
		int nl[2] = {pp.num_ref_idx_l0_default_active_minus1 + 1, pp.num_ref_idx_l1_default_active_minus1 + 1};
		if (st != 2) {
			if (b.u1()) {
				nl[0] = (int)b.ue() + 1;
				if (st == 1) nl[1] = (int)b.ue() + 1;
			}
			for (int l = 0; l < (st == 1 ? 2 : 1); l++)
				if (b.u1())
					while (b.ue() != 3) b.ue();
		}
		if ((pp.flags.weighted_pred_flag && st == 0) || (pp.weighted_bipred_idc == 1 && st == 1)) {
			b.ue();
			b.ue();
			for (int l = 0; l < (st == 1 ? 2 : 1); l++)
				for (int i = 0; i < nl[l]; i++) {
					if (b.u1()) b.se(), b.se();
					if (b.u1()) b.se(), b.se(), b.se(), b.se();
				}
		}
		bool ltIdr = false, adaptive = false;
		std::vector<std::array<int, 3>> mmco;
		if (refIdc) {
			if (idr) {
				b.u1();
				ltIdr = b.u1();
			} else if ((adaptive = b.u1())) {
				for (int op; (op = (int)b.ue());) {
					std::array<int, 3> m{op, 0, 0};
					if (op != 5) m[1] = (int)b.ue();
					if (op == 3) m[2] = (int)b.ue();
					mmco.push_back(m);
				}
			}
		}
		if (idr) {
			dpb.clear();
			epoch++;
			prevMsb = prevLsb = prevNumOff = 0;
		} else if (frameNum != prevNum && frameNum != (prevNum + 1) % maxNum) {
			DIE("unsupported: frame_num gap (%d after %d)", frameNum, prevNum);
		}
		if (!sp.pic_order_cnt_type) {
			const int maxLsb = 16 << sp.log2_max_pic_order_cnt_lsb_minus4;
			int msb = prevMsb;
			if (lsb < prevLsb && prevLsb - lsb >= maxLsb / 2) msb += maxLsb;
			else if (lsb > prevLsb && lsb - prevLsb > maxLsb / 2) msb -= maxLsb;
			poc[0] = msb + lsb;
			poc[1] = poc[0] + dBot;
			if (refIdc) prevMsb = msb, prevLsb = lsb;
		} else {
			const int off = idr ? 0 : prevNum > frameNum ? prevNumOff + maxNum : prevNumOff;
			poc[0] = poc[1] = idr ? 0 : 2 * (off + frameNum) - (refIdc ? 0 : 1);
			prevNumOff = off;
		}
		prevNum = frameNum;

		s.pics.push_back(std::make_unique<Pic>());
		cur = s.pics.back().get();
		Pic &p = *cur;
		addSlice(p, n);
		p.w = s.cw, p.h = s.ch;
		p.intra = st == 2;
		p.order = epoch * (1ll << 32) + std::min(poc[0], poc[1]);
		uint32_t used = 0;
		for (const D &d : dpb) {
			used |= 1u << d.slot;
			Ref q;
			q.slot = d.slot;
			q.s4.FrameNum = (uint16_t)(d.lt ? d.ltIdx : d.frameNum);
			q.s4.flags.used_for_long_term_reference = d.lt;
			q.s4.PicOrderCnt[0] = d.poc[0];
			q.s4.PicOrderCnt[1] = d.poc[1];
			p.refs.push_back(q);
		}
		p.setup.slot = freeSlot(used, s.slots);
		p.setup.s4.FrameNum = (uint16_t)frameNum;
		p.setup.s4.PicOrderCnt[0] = poc[0];
		p.setup.s4.PicOrderCnt[1] = poc[1];
		p.p4.flags.is_intra = st == 2;
		p.p4.flags.IdrPicFlag = idr;
		p.p4.flags.is_reference = refIdc != 0;
		p.p4.seq_parameter_set_id = sp.seq_parameter_set_id;
		p.p4.pic_parameter_set_id = pp.pic_parameter_set_id;
		p.p4.frame_num = (uint16_t)frameNum;
		p.p4.idr_pic_id = (uint16_t)idrId;
		p.p4.PicOrderCnt[0] = poc[0];
		p.p4.PicOrderCnt[1] = poc[1];

		if (!refIdc) continue;
		D me{p.setup.slot, frameNum, {poc[0], poc[1]}, ltIdr, 0};
		for (const auto &m : mmco) {
			auto wrap = [&](const D &d) { return d.frameNum > frameNum ? d.frameNum - maxNum : d.frameNum; };
			auto dropLt = [&](int idx) { dpb.erase(std::remove_if(dpb.begin(), dpb.end(), [&](const D &d) { return d.lt && d.ltIdx == idx; }), dpb.end()); };
			const int picNum = frameNum - (m[1] + 1);
			if (m[0] == 1) dpb.erase(std::remove_if(dpb.begin(), dpb.end(), [&](const D &d) { return !d.lt && wrap(d) == picNum; }), dpb.end());
			if (m[0] == 2) dropLt(m[1]);
			if (m[0] == 3) {
				dropLt(m[2]);
				for (D &d : dpb)
					if (!d.lt && wrap(d) == picNum) d.lt = true, d.ltIdx = m[2];
			}
			if (m[0] == 4) dpb.erase(std::remove_if(dpb.begin(), dpb.end(), [&](const D &d) { return d.lt && d.ltIdx >= m[1]; }), dpb.end());
			if (m[0] == 5) DIE("unsupported: MMCO 5");
			if (m[0] == 6) {
				dropLt(m[1]);
				me.lt = true;
				me.ltIdx = m[1];
			}
		}
		if (!adaptive && !idr && (int)dpb.size() >= std::max(1, (int)sp.max_num_ref_frames)) {
			auto o = dpb.end();
			auto wrap = [&](const D &d) { return d.frameNum > frameNum ? d.frameNum - maxNum : d.frameNum; };
			for (auto i = dpb.begin(); i != dpb.end(); ++i)
				if (!i->lt && (o == dpb.end() || wrap(*i) < wrap(*o))) o = i;
			if (o == dpb.end()) DIE("sliding window: only long-term pictures");
			dpb.erase(o);
		}
		dpb.push_back(me);
	}
	orderPics(s);
}

// ---- H.265 -------------------------------------------------------------------------------------------------------------

struct Rps { int nNeg = 0, nPos = 0, d[2][16] = {}; bool used[2][16] = {}; };

static Rps parseRps(Bits &b, int idx, int num, const std::vector<Rps> &sets, int *refDeltas)
{
	Rps r;
	if (refDeltas) *refDeltas = 0;
	if (idx && b.u1()) {   // predicted from another set
		const int di = idx == num ? (int)b.ue() + 1 : 1;
		const int sign = (int)b.u1(), abs = (int)b.ue() + 1, dr = (1 - 2 * sign) * abs;
		if (di > idx) DIE("RPS index");
		const Rps &q = sets[(size_t)(idx - di)];
		const int nd = q.nNeg + q.nPos;
		if (refDeltas) *refDeltas = nd;
		bool uc[33], ud[33];
		for (int j = 0; j <= nd; j++) {
			uc[j] = b.u1();
			ud[j] = uc[j] || b.u1();
		}
		for (int i = q.nPos - 1; i >= 0; i--)
			if (q.d[1][i] + dr < 0 && ud[q.nNeg + i]) r.used[0][r.nNeg] = uc[q.nNeg + i], r.d[0][r.nNeg++] = q.d[1][i] + dr;
		if (dr < 0 && ud[nd]) r.used[0][r.nNeg] = uc[nd], r.d[0][r.nNeg++] = dr;
		for (int i = 0; i < q.nNeg; i++)
			if (q.d[0][i] + dr < 0 && ud[i]) r.used[0][r.nNeg] = uc[i], r.d[0][r.nNeg++] = q.d[0][i] + dr;
		for (int i = q.nNeg - 1; i >= 0; i--)
			if (q.d[0][i] + dr > 0 && ud[i]) r.used[1][r.nPos] = uc[i], r.d[1][r.nPos++] = q.d[0][i] + dr;
		if (dr > 0 && ud[nd]) r.used[1][r.nPos] = uc[nd], r.d[1][r.nPos++] = dr;
		for (int i = 0; i < q.nPos; i++)
			if (q.d[1][i] + dr > 0 && ud[q.nNeg + i]) r.used[1][r.nPos] = uc[q.nNeg + i], r.d[1][r.nPos++] = q.d[1][i] + dr;
		return r;
	}
	r.nNeg = (int)b.ue();
	r.nPos = (int)b.ue();
	if (r.nNeg > 15 || r.nPos > 15) DIE("RPS size");
	for (int l = 0, n; l < 2; l++) {
		n = l ? r.nPos : r.nNeg;
		for (int i = 0, a = 0; i < n; i++) {
			a += (int)b.ue() + 1;
			r.d[l][i] = l ? a : -a;
			r.used[l][i] = b.u1();
		}
	}
	return r;
}

static StdVideoH265LevelIdc level5(int v)
{
	static const int t[] = {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
	for (int i = 0; i < 13; i++)
		if (t[i] == v) return (StdVideoH265LevelIdc)i;
	DIE("H.265 level %d", v);
}

static void parseH265(const Bytes &f, Stream &s)
{
	s.op = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
	auto &sp = s.sps5;
	auto &pp = s.pps5;
	std::vector<Rps> sets;
	struct D { int slot, poc; bool lt; };
	std::vector<D> dpb;
	long long epoch = -1;
	int prevTid0 = 0;
	bool afterEos = true;
	Pic *cur = nullptr;
	for (const Nal &n : splitNals(f)) {
		const int type = n.p[0] >> 1 & 63, tid = (n.p[1] & 7) - 1;
		const Bytes r = rbsp(n.p + 2, n.n - 2);
		Bits b(r.data(), r.size());
		auto ptl = [&](int subs) {
			b.u(2);
			s.ptl5.flags.general_tier_flag = b.u1();
			s.ptl5.general_profile_idc = (StdVideoH265ProfileIdc)b.u(5);
			b.u(32);
			s.ptl5.flags.general_progressive_source_flag = b.u1();
			s.ptl5.flags.general_interlaced_source_flag = b.u1();
			s.ptl5.flags.general_non_packed_constraint_flag = b.u1();
			s.ptl5.flags.general_frame_only_constraint_flag = b.u1();
			b.u(22);
			b.u(22);
			s.ptl5.general_level_idc = level5((int)b.u(8));
			bool pf[8], lf[8];
			for (int i = 0; i < subs; i++) pf[i] = b.u1(), lf[i] = b.u1();
			if (subs)
				for (int i = subs; i < 8; i++) b.u(2);
			for (int i = 0; i < subs; i++) {
				if (pf[i]) b.u(32), b.u(32), b.u(24);
				if (lf[i]) b.u(8);
			}
		};
		if (type == 32) {
			s.vps5 = {};
			s.vps5.vps_video_parameter_set_id = (uint8_t)b.u(4);
			b.u(8);
			s.vps5.vps_max_sub_layers_minus1 = (uint8_t)b.u(3);
			s.vps5.flags.vps_temporal_id_nesting_flag = b.u1();
			s.vps5.pDecPicBufMgr = &s.dpb5;
			s.vps5.pProfileTierLevel = &s.ptl5;
			continue;
		}
		if (type == 33) {
			sp = {};
			s.dpb5 = {};
			sp.sps_video_parameter_set_id = (uint8_t)b.u(4);
			sp.sps_max_sub_layers_minus1 = (uint8_t)b.u(3);
			sp.flags.sps_temporal_id_nesting_flag = b.u1();
			ptl(sp.sps_max_sub_layers_minus1);
			sp.sps_seq_parameter_set_id = (uint8_t)b.ue();
			sp.chroma_format_idc = (StdVideoH265ChromaFormatIdc)b.ue();
			NEED(sp.chroma_format_idc == 1, "H.265 other than 4:2:0");
			sp.pic_width_in_luma_samples = b.ue();
			sp.pic_height_in_luma_samples = b.ue();
			s.w = s.cw = (int)sp.pic_width_in_luma_samples;
			s.h = s.ch = (int)sp.pic_height_in_luma_samples;
			if (b.u1()) {
				sp.flags.conformance_window_flag = 1;
				sp.conf_win_left_offset = b.ue();
				sp.conf_win_right_offset = b.ue();
				sp.conf_win_top_offset = b.ue();
				sp.conf_win_bottom_offset = b.ue();
				NEED(!sp.conf_win_left_offset && !sp.conf_win_top_offset, "left / top crop");
				s.w -= 2 * (int)sp.conf_win_right_offset;
				s.h -= 2 * (int)sp.conf_win_bottom_offset;
			}
			sp.bit_depth_luma_minus8 = (uint8_t)b.ue();
			sp.bit_depth_chroma_minus8 = (uint8_t)b.ue();
			s.bits = 8 + sp.bit_depth_luma_minus8;
			NEED((s.bits == 8 || s.bits == 10) && sp.bit_depth_chroma_minus8 == sp.bit_depth_luma_minus8, "H.265 bit depth");
			sp.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)b.ue();
			sp.flags.sps_sub_layer_ordering_info_present_flag = b.u1();
			const int top = sp.sps_max_sub_layers_minus1;
			for (int i = sp.flags.sps_sub_layer_ordering_info_present_flag ? 0 : top; i <= top; i++) {
				s.dpb5.max_dec_pic_buffering_minus1[i] = (uint8_t)b.ue();
				s.dpb5.max_num_reorder_pics[i] = (uint8_t)b.ue();
				s.dpb5.max_latency_increase_plus1[i] = b.ue();
			}
			sp.log2_min_luma_coding_block_size_minus3 = (uint8_t)b.ue();
			sp.log2_diff_max_min_luma_coding_block_size = (uint8_t)b.ue();
			sp.log2_min_luma_transform_block_size_minus2 = (uint8_t)b.ue();
			sp.log2_diff_max_min_luma_transform_block_size = (uint8_t)b.ue();
			sp.max_transform_hierarchy_depth_inter = (uint8_t)b.ue();
			sp.max_transform_hierarchy_depth_intra = (uint8_t)b.ue();
			sp.flags.scaling_list_enabled_flag = b.u1();
			NEED(!sp.flags.scaling_list_enabled_flag, "H.265 scaling lists");
			sp.flags.amp_enabled_flag = b.u1();
			sp.flags.sample_adaptive_offset_enabled_flag = b.u1();
			if ((sp.flags.pcm_enabled_flag = b.u1())) {
				sp.pcm_sample_bit_depth_luma_minus1 = (uint8_t)b.u(4);
				sp.pcm_sample_bit_depth_chroma_minus1 = (uint8_t)b.u(4);
				sp.log2_min_pcm_luma_coding_block_size_minus3 = (uint8_t)b.ue();
				sp.log2_diff_max_min_pcm_luma_coding_block_size = (uint8_t)b.ue();
				sp.flags.pcm_loop_filter_disabled_flag = b.u1();
			}
			const int num = (int)b.ue();
			if (num > 64) DIE("RPS count");
			sp.num_short_term_ref_pic_sets = (uint8_t)num;
			sets.clear();
			s.rps5.assign((size_t)num, {});
			for (int i = 0; i < num; i++) {
				sets.push_back(parseRps(b, i, num, sets, nullptr));
				const Rps &q = sets.back();
				auto &o = s.rps5[(size_t)i];   // the explicit form, also for predicted sets
				o.num_negative_pics = (uint8_t)q.nNeg;
				o.num_positive_pics = (uint8_t)q.nPos;
				for (int l = 0; l < 2; l++)
					for (int j = 0, a = 0; j < (l ? q.nPos : q.nNeg); j++) {
						const int v = std::abs(q.d[l][j]);
						(l ? o.delta_poc_s1_minus1 : o.delta_poc_s0_minus1)[j] = (uint16_t)(v - a - 1);
						a = v;
						if (q.used[l][j]) {
							if (l) o.used_by_curr_pic_s1_flag |= (uint16_t)(1 << j);
							else o.used_by_curr_pic_s0_flag |= (uint16_t)(1 << j);
						}
					}
			}
			s.lt5 = {};
			if ((sp.flags.long_term_ref_pics_present_flag = b.u1())) {
				sp.num_long_term_ref_pics_sps = (uint8_t)b.ue();
				for (int i = 0; i < sp.num_long_term_ref_pics_sps; i++) {
					s.lt5.lt_ref_pic_poc_lsb_sps[i] = b.u(sp.log2_max_pic_order_cnt_lsb_minus4 + 4);
					s.lt5.used_by_curr_pic_lt_sps_flag |= b.u1() << i;
				}
			}
			sp.flags.sps_temporal_mvp_enabled_flag = b.u1();
			sp.flags.strong_intra_smoothing_enabled_flag = b.u1();
			sp.pProfileTierLevel = &s.ptl5;
			sp.pDecPicBufMgr = &s.dpb5;
			sp.pShortTermRefPicSet = s.rps5.data();
			sp.pLongTermRefPicsSps = &s.lt5;
			s.slots = std::min(17, s.dpb5.max_dec_pic_buffering_minus1[top] + 2);
			continue;
		}
		if (type == 34) {
			pp = {};
			pp.pps_pic_parameter_set_id = (uint8_t)b.ue();
			pp.pps_seq_parameter_set_id = (uint8_t)b.ue();
			pp.sps_video_parameter_set_id = sp.sps_video_parameter_set_id;
			pp.flags.dependent_slice_segments_enabled_flag = b.u1();
			pp.flags.output_flag_present_flag = b.u1();
			pp.num_extra_slice_header_bits = (uint8_t)b.u(3);
			pp.flags.sign_data_hiding_enabled_flag = b.u1();
			pp.flags.cabac_init_present_flag = b.u1();
			pp.num_ref_idx_l0_default_active_minus1 = (uint8_t)b.ue();
			pp.num_ref_idx_l1_default_active_minus1 = (uint8_t)b.ue();
			pp.init_qp_minus26 = (int8_t)b.se();
			pp.flags.constrained_intra_pred_flag = b.u1();
			pp.flags.transform_skip_enabled_flag = b.u1();
			if ((pp.flags.cu_qp_delta_enabled_flag = b.u1())) pp.diff_cu_qp_delta_depth = (uint8_t)b.ue();
			pp.pps_cb_qp_offset = (int8_t)b.se();
			pp.pps_cr_qp_offset = (int8_t)b.se();
			pp.flags.pps_slice_chroma_qp_offsets_present_flag = b.u1();
			pp.flags.weighted_pred_flag = b.u1();
			pp.flags.weighted_bipred_flag = b.u1();
			pp.flags.transquant_bypass_enabled_flag = b.u1();
			pp.flags.tiles_enabled_flag = b.u1();
			pp.flags.entropy_coding_sync_enabled_flag = b.u1();
			if (pp.flags.tiles_enabled_flag) {
				pp.num_tile_columns_minus1 = (uint8_t)b.ue();
				pp.num_tile_rows_minus1 = (uint8_t)b.ue();
				if (!(pp.flags.uniform_spacing_flag = b.u1())) {
					for (int i = 0; i < pp.num_tile_columns_minus1; i++) pp.column_width_minus1[i] = (uint16_t)b.ue();
					for (int i = 0; i < pp.num_tile_rows_minus1; i++) pp.row_height_minus1[i] = (uint16_t)b.ue();
				}
				pp.flags.loop_filter_across_tiles_enabled_flag = b.u1();
			}
			pp.flags.pps_loop_filter_across_slices_enabled_flag = b.u1();
			if ((pp.flags.deblocking_filter_control_present_flag = b.u1())) {
				pp.flags.deblocking_filter_override_enabled_flag = b.u1();
				if (!(pp.flags.pps_deblocking_filter_disabled_flag = b.u1())) {
					pp.pps_beta_offset_div2 = (int8_t)b.se();
					pp.pps_tc_offset_div2 = (int8_t)b.se();
				}
			}
			NEED(!b.u1(), "H.265 PPS scaling lists");
			pp.flags.lists_modification_present_flag = b.u1();
			pp.log2_parallel_merge_level_minus2 = (uint8_t)b.ue();
			pp.flags.slice_segment_header_extension_present_flag = b.u1();
			NEED(!b.u1(), "H.265 PPS extensions");
			continue;
		}
		if (type == 36 || type == 37) afterEos = true;
		if (type > 21 || (type > 9 && type < 16)) continue;
		NEED((n.p[0] & 1) == 0 && (n.p[1] >> 3) == 0, "layers");
		if (!b.u1()) {
			if (!cur) DIE("slice without a first slice");
			addSlice(*cur, n);
			continue;
		}
		const bool irap = type >= 16 && type <= 23, idr = type == 19 || type == 20;
		if (irap) b.u1();
		if (b.ue() != pp.pps_pic_parameter_set_id) DIE("slice names another PPS");
		b.u(pp.num_extra_slice_header_bits);
		const int st = (int)b.ue();
		if (pp.flags.output_flag_present_flag) NEED(b.u1(), "pic_output_flag 0");
		const int maxLsb = 16 << sp.log2_max_pic_order_cnt_lsb_minus4;
		int poc = 0, rpsBits = 0, refDeltas = 0;
		bool spsRps = false;
		Rps rps;
		std::vector<std::pair<int, bool>> lts;   // POC or POC lsb (msb absent), used
		std::vector<bool> ltMsb;
		if (!idr) {
			const int lsb = (int)b.u(sp.log2_max_pic_order_cnt_lsb_minus4 + 4);
			int msb = 0;
			if (!(irap && afterEos)) {
				const int pl = prevTid0 & (maxLsb - 1), pm = prevTid0 - pl;
				msb = lsb < pl && pl - lsb >= maxLsb / 2 ? pm + maxLsb : lsb > pl && lsb - pl > maxLsb / 2 ? pm - maxLsb : pm;
			}
			poc = msb + lsb;
			spsRps = b.u1();
			if (!spsRps) {
				const size_t at = b.pos;
				rps = parseRps(b, sp.num_short_term_ref_pic_sets, sp.num_short_term_ref_pic_sets, sets, &refDeltas);
				rpsBits = (int)(b.pos - at);
			} else {
				int c = 0;
				while ((1 << c) < sp.num_short_term_ref_pic_sets) c++;
				rps = sets.at(c ? b.u(c) : 0);
			}
			if (sp.flags.long_term_ref_pics_present_flag) {
				const int ns = sp.num_long_term_ref_pics_sps ? (int)b.ue() : 0, np = (int)b.ue();
				int c = 0, dm = 0;
				while ((1 << c) < sp.num_long_term_ref_pics_sps) c++;
				for (int i = 0; i < ns + np; i++) {
					int v;
					bool u;
					if (i < ns) {
						const uint32_t k = c ? b.u(c) : 0;
						v = (int)s.lt5.lt_ref_pic_poc_lsb_sps[k];
						u = s.lt5.used_by_curr_pic_lt_sps_flag >> k & 1;
					} else {
						v = (int)b.u(sp.log2_max_pic_order_cnt_lsb_minus4 + 4);
						u = b.u1();
					}
					const bool m = b.u1();
					if (m) {
						const int d = (int)b.ue();
						dm = i == 0 || i == ns ? d : dm + d;
						v += poc - dm * maxLsb - (poc & (maxLsb - 1));
					}
					lts.push_back({v, u});
					ltMsb.push_back(m);
				}
			}
		}
		const bool newSeq = idr || (irap && afterEos);
		if (newSeq) {
			dpb.clear();
			epoch++;
		}
		afterEos = false;
		if (!tid && !(type >= 6 && type <= 9) && !(type < 16 && !(type & 1))) prevTid0 = poc;

		s.pics.push_back(std::make_unique<Pic>());
		cur = s.pics.back().get();
		Pic &p = *cur;
		addSlice(p, n);
		p.w = s.cw, p.h = s.ch;
		p.intra = irap;
		(void)st;
		p.order = epoch * (1ll << 32) + poc;
		memset(p.p5.RefPicSetStCurrBefore, 0xff, 8);
		memset(p.p5.RefPicSetStCurrAfter, 0xff, 8);
		memset(p.p5.RefPicSetLtCurr, 0xff, 8);
		std::vector<D> keep;
		for (size_t i = 0, k = 0; i < lts.size(); i++) {
			bool found = false;
			for (const D &d : dpb)
				if ((ltMsb[i] ? d.poc : d.poc & (maxLsb - 1)) == lts[i].first) {
					keep.push_back({d.slot, d.poc, true});
					if (lts[i].second) p.p5.RefPicSetLtCurr[k++] = (uint8_t)d.slot;
					found = true;
					break;
				}
			if (!found && lts[i].second) DIE("long-term reference %d missing", lts[i].first);
		}
		for (int l = 0; l < 2; l++)
			for (int i = 0, k = 0; i < (l ? rps.nPos : rps.nNeg); i++) {
				bool found = false;
				for (const D &d : dpb)
					if (!d.lt && d.poc == poc + rps.d[l][i]) {
						keep.push_back(d);
						if (rps.used[l][i]) (l ? p.p5.RefPicSetStCurrAfter : p.p5.RefPicSetStCurrBefore)[k++] = (uint8_t)d.slot;
						found = true;
						break;
					}
				if (!found && rps.used[l][i]) DIE("picture %zu: reference POC %d missing", s.pics.size() - 1, poc + rps.d[l][i]);
			}
		dpb = keep;
		uint32_t used = 0;
		for (const D &d : dpb) {
			used |= 1u << d.slot;
			Ref q;
			q.slot = d.slot;
			q.s5.PicOrderCntVal = d.poc;
			q.s5.flags.used_for_long_term_reference = d.lt;
			p.refs.push_back(q);
		}
		p.setup.slot = freeSlot(used, s.slots);
		p.setup.s5.PicOrderCntVal = poc;
		p.p5.flags.IrapPicFlag = irap;
		p.p5.flags.IdrPicFlag = idr;
		p.p5.flags.IsReference = 1;
		p.p5.flags.short_term_ref_pic_set_sps_flag = spsRps;
		p.p5.sps_video_parameter_set_id = sp.sps_video_parameter_set_id;
		p.p5.pps_seq_parameter_set_id = pp.pps_seq_parameter_set_id;
		p.p5.pps_pic_parameter_set_id = pp.pps_pic_parameter_set_id;
		p.p5.NumDeltaPocsOfRefRpsIdx = (uint8_t)refDeltas;
		p.p5.PicOrderCntVal = poc;
		p.p5.NumBitsForSTRefPicSetInSlice = (uint16_t)rpsBits;
		dpb.push_back({p.setup.slot, poc, false});
	}
	orderPics(s);
}

// ---- IVF ---------------------------------------------------------------------------------------------------------------

static std::vector<Nal> splitIvf(const Bytes &f)
{
	std::vector<Nal> v;
	if (f.size() < 32 || memcmp(f.data(), "DKIF", 4)) DIE("not an IVF file");
	for (size_t o = 32; o + 12 <= f.size();) {
		const size_t n = f[o] | f[o + 1] << 8 | f[o + 2] << 16 | (size_t)f[o + 3] << 24;
		o += 12;
		if (o + n > f.size()) DIE("IVF frame past the end");
		v.push_back({&f[o], n});
		o += n;
	}
	return v;
}

// ---- AV1 ---------------------------------------------------------------------------------------------------------------

struct Av1Ref {
	bool valid = false;
	int slot = -1, pic = -1, type = 0, hint = 0, w = 0, h = 0, rw = 0, rh = 0, uw = 0;
	uint32_t id = 0;
	uint8_t saved[8] = {};
	int32_t gm[8][6];
	int8_t rd[8], md[2];
	StdVideoAV1Segmentation sg{};
	bool showable = false, noCdf = false, segOn = false;
};

struct Av1 {
	Stream &s;
	Av1Ref ref[8];
	bool reducedStill = false, decoderModel = false, equalPic = false;
	int bufRemovalLen = 0, opCount = 0, opIdc[32] = {}, timeLen = 0;
	bool opModel[32] = {};
	explicit Av1(Stream &st) : s(st) {}

	static int lg2(int v) { int r = 0; while (v > 1) v >>= 1, r++; return r; }
	static int tileLog2(int blk, int target) { int k = 0; while ((blk << k) < target) k++; return k; }
	int relDist(int a, int b) const {
		if (!s.seq1.flags.enable_order_hint) return 0;
		const int d = a - b, m = 1 << s.seq1.order_hint_bits_minus_1;
		return (d & (m - 1)) - (d & m);
	}
	static uint32_t uvlc(Bits &b) {
		int z = 0;
		while (!b.u1()) z++;
		return z >= 32 ? 0xffffffffu : b.u(z) + (1u << z) - 1;
	}

	void sequence(Bits b) {
		auto &q = s.seq1;
		auto &c = s.cc1;
		q = {};
		c = {};
		q.seq_profile = (StdVideoAV1Profile)b.u(3);
		NEED(q.seq_profile == 0, "AV1 profile other than Main");
		q.flags.still_picture = b.u1();
		NEED(!b.u1(), "reduced still picture header");
		if (b.u1()) {
			b.u(32);
			b.u(32);
			if ((equalPic = b.u1())) uvlc(b);
			if ((decoderModel = b.u1())) {
				const int dl = (int)b.u(5) + 1;
				b.u(32);
				bufRemovalLen = (int)b.u(5) + 1;
				timeLen = (int)b.u(5) + 1;
				(void)dl;
				NEED(false, "AV1 decoder model");
			}
		}
		const bool disp = b.u1();
		q.flags.initial_display_delay_present_flag = disp;
		opCount = (int)b.u(5) + 1;
		for (int i = 0; i < opCount; i++) {
			opIdc[i] = (int)b.u(12);
			if (b.u(5) > 7) b.u1();
			if (disp && b.u1()) b.u(4);
		}
		NEED(opCount == 1, "AV1 scalable operating points");
		q.frame_width_bits_minus_1 = (uint8_t)b.u(4);
		q.frame_height_bits_minus_1 = (uint8_t)b.u(4);
		q.max_frame_width_minus_1 = (uint16_t)b.u(q.frame_width_bits_minus_1 + 1);
		q.max_frame_height_minus_1 = (uint16_t)b.u(q.frame_height_bits_minus_1 + 1);
		if ((q.flags.frame_id_numbers_present_flag = b.u1())) {
			q.delta_frame_id_length_minus_2 = (uint8_t)b.u(4);
			q.additional_frame_id_length_minus_1 = (uint8_t)b.u(3);
		}
		q.flags.use_128x128_superblock = b.u1();
		q.flags.enable_filter_intra = b.u1();
		q.flags.enable_intra_edge_filter = b.u1();
		q.flags.enable_interintra_compound = b.u1();
		q.flags.enable_masked_compound = b.u1();
		q.flags.enable_warped_motion = b.u1();
		q.flags.enable_dual_filter = b.u1();
		if ((q.flags.enable_order_hint = b.u1())) {
			q.flags.enable_jnt_comp = b.u1();
			q.flags.enable_ref_frame_mvs = b.u1();
		}
		q.seq_force_screen_content_tools = b.u1() ? 2 : (uint8_t)b.u1();
		q.seq_force_integer_mv = 2;
		if (q.seq_force_screen_content_tools) q.seq_force_integer_mv = b.u1() ? 2 : (uint8_t)b.u1();
		if (q.flags.enable_order_hint) q.order_hint_bits_minus_1 = (uint8_t)b.u(3);
		q.flags.enable_superres = b.u1();
		q.flags.enable_cdef = b.u1();
		q.flags.enable_restoration = b.u1();
		c.BitDepth = b.u1() ? 10 : 8;
		s.bits = c.BitDepth;
		NEED(!b.u1(), "monochrome");
		c.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED;
		c.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
		c.matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
		if (b.u1()) {
			c.flags.color_description_present_flag = 1;
			c.color_primaries = (StdVideoAV1ColorPrimaries)b.u(8);
			c.transfer_characteristics = (StdVideoAV1TransferCharacteristics)b.u(8);
			c.matrix_coefficients = (StdVideoAV1MatrixCoefficients)b.u(8);
		}
		c.flags.color_range = b.u1();
		c.subsampling_x = c.subsampling_y = 1;
		c.chroma_sample_position = (StdVideoAV1ChromaSamplePosition)b.u(2);
		c.flags.separate_uv_delta_q = b.u1();
		q.flags.film_grain_params_present = b.u1();
		q.pColorConfig = &c;
		s.w = s.cw = q.max_frame_width_minus_1 + 1;
		s.h = s.ch = q.max_frame_height_minus_1 + 1;
		s.slots = 9;
	}

	static int32_t subexp(Bits &b, int mx) {   // decode_unsigned_subexp_with_ref's inner part
		int i = 0, mk = 0;
		const int k = 3;
		for (;;) {
			const int b2 = i ? k + i - 1 : k, a = 1 << b2;
			if (mx <= mk + 3 * a) {
				const int n = mx - mk, w = lg2(n) + 1, m = (1 << w) - n;
				const int v = w > 1 ? (int)b.u(w - 1) : 0;
				return mk + (v < m ? v : (v << 1) - m + (int)b.u1());
			}
			if (!b.u1()) return mk + (int)b.u(b2);
			i++;
			mk += a;
		}
	}
	static int32_t invRecenter(int r, int v) { return v > 2 * r ? v : v & 1 ? r - ((v + 1) >> 1) : r + (v >> 1); }
	static int32_t signedSubexpRef(Bits &b, int low, int high, int r) {
		const int mx = high - low;
		r -= low;
		const int v = subexp(b, mx);
		const int x = (r << 1) <= mx ? invRecenter(r, v) : mx - 1 - invRecenter(mx - 1 - r, v);
		return x + low;
	}

	// One frame header (+ its tiles, from an OBU_FRAME or the OBU_TILE_GROUPs that follow). Returns the new picture or null.
	Pic *frame(Bits &b, int tempId, int spatId) {
		(void)tempId;
		(void)spatId;
		const auto &q = s.seq1;
		const int idLen = q.flags.frame_id_numbers_present_flag ? q.additional_frame_id_length_minus_1 + q.delta_frame_id_length_minus_2 + 3 : 0;
		if (b.u1()) {   // show_existing_frame
			const int i = (int)b.u(3);
			if (idLen) b.u(idLen);
			if (!ref[i].valid) DIE("show_existing_frame of an empty slot");
			NEED(ref[i].type != 0, "show_existing_frame of a key frame");
			s.showList.push_back(ref[i].pic);
			s.shown++;
			return nullptr;
		}
		auto up = std::make_unique<Pic>();
		Pic &p = *up;
		auto &i = p.p1;
		auto &fl = i.flags;
		const int type = (int)b.u(2);   // 0 key, 1 inter, 2 intra only, 3 switch
		const bool intra = type == 0 || type == 2, show = b.u1();
		bool showable = type != 0;
		if (!show) showable = b.u1();
		const bool er = type == 3 || (type == 0 && show) ? true : (bool)b.u1();
		fl.error_resilient_mode = er;
		i.frame_type = (StdVideoAV1FrameType)type;
		p.intra = intra;
		if (type == 0 && show)
			for (auto &r : ref) r.valid = false, r.hint = 0;
		fl.disable_cdf_update = b.u1();
		fl.allow_screen_content_tools = q.seq_force_screen_content_tools == 2 ? b.u1() : q.seq_force_screen_content_tools;
		if (fl.allow_screen_content_tools) fl.force_integer_mv = q.seq_force_integer_mv == 2 ? b.u1() : q.seq_force_integer_mv;
		if (intra) fl.force_integer_mv = 1;
		if (idLen) i.current_frame_id = b.u(idLen);
		fl.frame_size_override_flag = type == 3 ? 1 : b.u1();
		const int hb = q.flags.enable_order_hint ? q.order_hint_bits_minus_1 + 1 : 0;
		i.OrderHint = (uint8_t)b.u(hb);
		i.primary_ref_frame = intra || er ? 7 : (uint8_t)b.u(3);
		i.refresh_frame_flags = type == 3 || (type == 0 && show) ? 0xff : (uint8_t)b.u(8);
		if ((!intra || i.refresh_frame_flags != 0xff) && er && q.flags.enable_order_hint)
			for (int k = 0; k < 8; k++) {
				const int h = (int)b.u(hb);
				if (h != ref[k].hint || !ref[k].valid) DIE("reference order hint mismatch");
			}
		int fw = 0, fh = 0, uw = 0, rw = 0, rh = 0, den = 8, refIdx[7] = {0};
		auto superres = [&] {
			fl.use_superres = q.flags.enable_superres ? b.u1() : 0;
			den = 8;
			if (fl.use_superres) {
				i.coded_denom = (uint8_t)b.u(3);
				den = i.coded_denom + 9;
			}
			uw = fw;
			fw = (uw * 8 + den / 2) / den;
		};
		auto frameSize = [&] {
			if (fl.frame_size_override_flag) {
				fw = (int)b.u(q.frame_width_bits_minus_1 + 1) + 1;
				fh = (int)b.u(q.frame_height_bits_minus_1 + 1) + 1;
			} else {
				fw = q.max_frame_width_minus_1 + 1;
				fh = q.max_frame_height_minus_1 + 1;
			}
			superres();
		};
		auto renderSize = [&] {
			rw = uw, rh = fh;
			if ((fl.render_and_frame_size_different = b.u1())) rw = (int)b.u(16) + 1, rh = (int)b.u(16) + 1;
		};
		if (intra) {
			frameSize();
			renderSize();
			if (fl.allow_screen_content_tools && uw == fw) fl.allow_intrabc = b.u1();
		} else {
			fl.frame_refs_short_signaling = q.flags.enable_order_hint ? b.u1() : 0;
			NEED(!fl.frame_refs_short_signaling, "frame_refs_short_signaling");
			for (int k = 0; k < 7; k++) {
				refIdx[k] = (int)b.u(3);
				if (idLen) b.u(q.delta_frame_id_length_minus_2 + 2);
				if (!ref[refIdx[k]].valid) DIE("reference to an empty slot");
			}
			bool found = false;
			if (fl.frame_size_override_flag && !er)
				for (int k = 0; k < 7 && !found; k++)
					if ((found = b.u1())) {
						const Av1Ref &r = ref[refIdx[k]];
						fw = r.uw, fh = r.h, rw = r.rw, rh = r.rh;
						superres();
					}
			if (!found) {
				frameSize();
				renderSize();
			}
			fl.allow_high_precision_mv = fl.force_integer_mv ? 0 : b.u1();
			fl.is_filter_switchable = b.u1();
			i.interpolation_filter = fl.is_filter_switchable ? STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE : (StdVideoAV1InterpolationFilter)b.u(2);
			fl.is_motion_mode_switchable = b.u1();
			fl.use_ref_frame_mvs = er || !q.flags.enable_ref_frame_mvs ? 0 : b.u1();
			for (int k = 0; k < 7; k++) i.OrderHints[k + 1] = (uint8_t)ref[refIdx[k]].hint;
		}
		NEED(uw == s.cw && fh == s.ch, "AV1 frame size changes");
		fl.disable_frame_end_update_cdf = fl.disable_cdf_update ? 1 : b.u1();
		const Av1Ref *prim = i.primary_ref_frame == 7 ? nullptr : &ref[refIdx[i.primary_ref_frame]];

		// tile_info
		const int miC = 2 * ((fw + 7) >> 3), miR = 2 * ((fh + 7) >> 3), sh = q.flags.use_128x128_superblock ? 5 : 4;
		const int sbC = (miC + (1 << sh) - 1) >> sh, sbR = (miR + (1 << sh) - 1) >> sh;
		const int maxW = 4096 >> (sh + 2);
		int maxA = (4096 * 2304) >> (2 * (sh + 2));
		const int minC = tileLog2(maxW, sbC), maxC = tileLog2(1, std::min(sbC, 64)), maxR = tileLog2(1, std::min(sbR, 64));
		const int minT = std::max(minC, tileLog2(maxA, sbR * sbC));
		int cl = minC, rl = 0, nc = 0, nr = 0;
		auto &t = p.ti;
		if ((t.flags.uniform_tile_spacing_flag = b.u1())) {
			while (cl < maxC && b.u1()) cl++;
			const int tw = (sbC + (1 << cl) - 1) >> cl;
			for (int x = 0; x < sbC; x += tw) p.colS[nc] = (uint16_t)(x << sh), p.colW[nc++] = (uint16_t)(std::min(tw, sbC - x) - 1);
			rl = std::max(minT - cl, 0);
			while (rl < maxR && b.u1()) rl++;
			const int th = (sbR + (1 << rl) - 1) >> rl;
			for (int y = 0; y < sbR; y += th) p.rowS[nr] = (uint16_t)(y << sh), p.rowH[nr++] = (uint16_t)(std::min(th, sbR - y) - 1);
		} else {
			auto ns = [&](int n) {
				const int w = lg2(n) + 1, m = (1 << w) - n, v = w > 1 ? (int)b.u(w - 1) : 0;
				return v < m ? v : (v << 1) - m + (int)b.u1();
			};
			int widest = 0;
			for (int x = 0; x < sbC;) {
				const int v = ns(std::min(sbC - x, maxW)) + 1;
				p.colS[nc] = (uint16_t)(x << sh), p.colW[nc++] = (uint16_t)(v - 1);
				widest = std::max(widest, v);
				x += v;
			}
			cl = tileLog2(1, nc);
			maxA = minT > 0 ? (sbR * sbC) >> (minT + 1) : sbR * sbC;
			const int maxH = std::max(maxA / widest, 1);
			for (int y = 0; y < sbR;) {
				const int v = ns(std::min(sbR - y, maxH)) + 1;
				p.rowS[nr] = (uint16_t)(y << sh), p.rowH[nr++] = (uint16_t)(v - 1);
				y += v;
			}
			rl = tileLog2(1, nr);
		}
		p.colS[nc] = (uint16_t)miC, p.rowS[nr] = (uint16_t)miR;
		t.TileCols = (uint8_t)nc, t.TileRows = (uint8_t)nr;
		p.tileBits = cl + rl;
		if (cl + rl) {
			t.context_update_tile_id = (uint16_t)b.u(cl + rl);
			t.tile_size_bytes_minus_1 = (uint8_t)b.u(2);
		}
		t.pMiColStarts = p.colS, t.pMiRowStarts = p.rowS, t.pWidthInSbsMinus1 = p.colW, t.pHeightInSbsMinus1 = p.rowH;

		// quantization
		auto dq = [&]() -> int8_t { return b.u1() ? (int8_t)b.su(7) : (int8_t)0; };
		auto &z = p.qz;
		z.base_q_idx = (uint8_t)b.u(8);
		z.DeltaQYDc = dq();
		z.flags.diff_uv_delta = s.cc1.flags.separate_uv_delta_q ? b.u1() : 0;
		z.DeltaQUDc = dq();
		z.DeltaQUAc = dq();
		z.DeltaQVDc = z.DeltaQUDc, z.DeltaQVAc = z.DeltaQUAc;
		if (z.flags.diff_uv_delta) z.DeltaQVDc = dq(), z.DeltaQVAc = dq();
		if ((z.flags.using_qmatrix = b.u1())) {
			z.qm_y = (uint8_t)b.u(4);
			z.qm_u = (uint8_t)b.u(4);
			z.qm_v = s.cc1.flags.separate_uv_delta_q ? (uint8_t)b.u(4) : z.qm_u;
		}

		// segmentation
		static const int sb[8] = {8, 6, 6, 6, 6, 3, 0, 0}, smax[8] = {255, 63, 63, 63, 63, 7, 0, 0};
		if ((fl.segmentation_enabled = b.u1())) {
			bool data = true;
			fl.segmentation_update_map = 1;
			if (prim) {
				fl.segmentation_update_map = b.u1();
				if (fl.segmentation_update_map) fl.segmentation_temporal_update = b.u1();
				data = b.u1();
			}
			fl.segmentation_update_data = data;
			if (data) {
				for (int g = 0; g < 8; g++)
					for (int k = 0; k < 8; k++)
						if (b.u1()) {
							p.sg.FeatureEnabled[g] |= (uint8_t)(1 << k);
							const int v = k < 5 ? b.su(1 + sb[k]) : (int)b.u(sb[k]);
							p.sg.FeatureData[g][k] = (int16_t)(k < 5 ? std::clamp(v, -smax[k], smax[k]) : std::min(v, smax[k]));
						}
			} else {
				p.sg = prim->sg;
			}
		}
		if (z.base_q_idx) fl.delta_q_present = b.u1();
		if (fl.delta_q_present) {
			i.delta_q_res = (uint8_t)b.u(2);
			if (!fl.allow_intrabc) fl.delta_lf_present = b.u1();
			if (fl.delta_lf_present) {
				i.delta_lf_res = (uint8_t)b.u(2);
				fl.delta_lf_multi = b.u1();
			}
		}
		bool lossless = true;
		for (int g = 0; g < 8; g++) {
			int qi = z.base_q_idx;
			if (fl.segmentation_enabled && (p.sg.FeatureEnabled[g] & 1)) qi = std::clamp(qi + p.sg.FeatureData[g][0], 0, 255);
			lossless &= !qi && !z.DeltaQYDc && !z.DeltaQUDc && !z.DeltaQUAc && !z.DeltaQVDc && !z.DeltaQVAc;
		}
		const bool allLossless = lossless && fw == uw;

		// loop filter
		static const int8_t rdDef[8] = {1, 0, 0, 0, -1, 0, -1, -1};
		auto &l = p.lf;
		memcpy(l.loop_filter_ref_deltas, prim ? prim->rd : rdDef, 8);
		if (prim) memcpy(l.loop_filter_mode_deltas, prim->md, 2);
		if (lossless || fl.allow_intrabc) {
			memcpy(l.loop_filter_ref_deltas, rdDef, 8);
			memset(l.loop_filter_mode_deltas, 0, 2);
		} else {
			l.loop_filter_level[0] = (uint8_t)b.u(6);
			l.loop_filter_level[1] = (uint8_t)b.u(6);
			if (l.loop_filter_level[0] || l.loop_filter_level[1]) {
				l.loop_filter_level[2] = (uint8_t)b.u(6);
				l.loop_filter_level[3] = (uint8_t)b.u(6);
			}
			l.loop_filter_sharpness = (uint8_t)b.u(3);
			if ((l.flags.loop_filter_delta_enabled = b.u1()) && (l.flags.loop_filter_delta_update = b.u1())) {
				for (int k = 0; k < 8; k++)
					if (b.u1()) l.update_ref_delta |= (uint8_t)(1 << k), l.loop_filter_ref_deltas[k] = (int8_t)b.su(7);
				for (int k = 0; k < 2; k++)
					if (b.u1()) l.update_mode_delta |= (uint8_t)(1 << k), l.loop_filter_mode_deltas[k] = (int8_t)b.su(7);
			}
		}
		// CDEF
		if (!lossless && !fl.allow_intrabc && q.flags.enable_cdef) {
			p.cd.cdef_damping_minus_3 = (uint8_t)b.u(2);
			p.cd.cdef_bits = (uint8_t)b.u(2);
			for (int k = 0; k < 1 << p.cd.cdef_bits; k++) {
				p.cd.cdef_y_pri_strength[k] = (uint8_t)b.u(4);
				p.cd.cdef_y_sec_strength[k] = (uint8_t)b.u(2);
				p.cd.cdef_uv_pri_strength[k] = (uint8_t)b.u(4);
				p.cd.cdef_uv_sec_strength[k] = (uint8_t)b.u(2);
			}
		}
		// loop restoration
		for (auto &x : p.lr.LoopRestorationSize) x = 1;
		if (!allLossless && !fl.allow_intrabc && q.flags.enable_restoration) {
			static const StdVideoAV1FrameRestorationType remap[4] = {
				STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SWITCHABLE,
				STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_WIENER, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SGRPROJ};
			for (int k = 0; k < 3; k++) {
				const uint32_t v = b.u(2);
				p.lr.FrameRestorationType[k] = remap[v];
				if (v) {
					fl.UsesLr = 1;
					if (k) fl.usesChromaLr = 1;
				}
			}
			if (fl.UsesLr) {
				int us = (int)b.u1();
				if (!q.flags.use_128x128_superblock && us) us += (int)b.u1();
				else if (q.flags.use_128x128_superblock) us++;
				const int uv = fl.usesChromaLr ? (int)b.u1() : 0;
				p.lr.LoopRestorationSize[0] = (uint16_t)(1 + us);   // log2(size) - 5, as RADV and FFmpeg use this field
				p.lr.LoopRestorationSize[1] = p.lr.LoopRestorationSize[2] = (uint16_t)(1 + us - uv);
			}
		}
		i.TxMode = lossless ? STD_VIDEO_AV1_TX_MODE_ONLY_4X4 : b.u1() ? STD_VIDEO_AV1_TX_MODE_SELECT : STD_VIDEO_AV1_TX_MODE_LARGEST;
		fl.reference_select = intra ? 0 : b.u1();
		// skip mode
		if (!intra && fl.reference_select && q.flags.enable_order_hint) {
			int fi = -1, bi = -1, fhh = 0, bh = 0;
			for (int k = 0; k < 7; k++) {
				const int h = ref[refIdx[k]].hint;
				if (relDist(h, i.OrderHint) < 0) {
					if (fi < 0 || relDist(h, fhh) > 0) fi = k, fhh = h;
				} else if (relDist(h, i.OrderHint) > 0) {
					if (bi < 0 || relDist(h, bh) < 0) bi = k, bh = h;
				}
			}
			bool ok = false;
			if (fi >= 0 && bi >= 0) {
				ok = true;
				i.SkipModeFrame[0] = (uint8_t)(1 + std::min(fi, bi));
				i.SkipModeFrame[1] = (uint8_t)(1 + std::max(fi, bi));
			} else if (fi >= 0) {
				int si = -1, shh = 0;
				for (int k = 0; k < 7; k++) {
					const int h = ref[refIdx[k]].hint;
					if (relDist(h, fhh) < 0 && (si < 0 || relDist(h, shh) > 0)) si = k, shh = h;
				}
				if (si >= 0) {
					ok = true;
					i.SkipModeFrame[0] = (uint8_t)(1 + std::min(fi, si));
					i.SkipModeFrame[1] = (uint8_t)(1 + std::max(fi, si));
				}
			}
			if (ok) fl.skip_mode_present = b.u1();
		}
		fl.allow_warped_motion = intra || er || !q.flags.enable_warped_motion ? 0 : b.u1();
		fl.reduced_tx_set = b.u1();
		// global motion
		for (auto &g : p.gm.gm_params)
			for (int k = 0; k < 6; k++) g[k] = k == 2 || k == 5 ? 1 << 16 : 0;
		if (!intra)
			for (int r = 1; r <= 7; r++) {
				int gt = 0;
				if (b.u1()) gt = b.u1() ? 2 : b.u1() ? 1 : 3;
				p.gm.GmType[r] = (uint8_t)gt;
				int32_t *g = p.gm.gm_params[r];
				int32_t prev[6] = {0, 0, 1 << 16, 0, 0, 1 << 16};
				if (prim) memcpy(prev, prim->gm[r], sizeof prev);
				auto rd = [&](int idx) {
					int ab = 12, pb = 15;
					if (idx < 2) {
						if (gt == 1) ab = 9 - !fl.allow_high_precision_mv, pb = 3 - !fl.allow_high_precision_mv;
						else ab = 12, pb = 6;
					}
					const int pd = 16 - pb, rnd = idx % 3 == 2 ? 1 << 16 : 0, sub = idx % 3 == 2 ? 1 << pb : 0, mx = 1 << ab;
					g[idx] = (signedSubexpRef(b, -mx, mx + 1, (prev[idx] >> pd) - sub) << pd) + rnd;
				};
				if (gt >= 2) {
					rd(2);
					rd(3);
					if (gt == 3) rd(4), rd(5);
					else g[4] = -g[3], g[5] = g[2];
				}
				if (gt >= 1) rd(0), rd(1);
			}
		if (q.flags.film_grain_params_present && (show || showable)) NEED(!b.u1(), "film grain");

		// references and slots
		p.w = uw, p.h = fh;
		uint32_t used = 0;
		for (const auto &r : ref)
			if (r.valid) used |= 1u << r.slot;
		p.setup.slot = freeSlot(used, 9);
		auto fill = [&](Ref &o, const Av1Ref &r) {
			o.slot = r.slot;
			o.s1.flags.disable_frame_end_update_cdf = r.noCdf;
			o.s1.flags.segmentation_enabled = r.segOn;
			o.s1.frame_type = (uint8_t)r.type;
			o.s1.OrderHint = (uint8_t)r.hint;
			memcpy(o.s1.SavedOrderHints, r.saved, 8);
			for (int k = 1; k < 8; k++)
				if (relDist(r.hint, r.saved[k]) < 0) o.s1.RefFrameSignBias |= (uint8_t)(1 << k);
		};
		for (int k = 0; k < 7; k++) p.k1.referenceNameSlotIndices[k] = -1;
		if (!intra)
			for (int k = 0; k < 7; k++) {
				const Av1Ref &r = ref[refIdx[k]];
				p.k1.referenceNameSlotIndices[k] = r.slot;
				if (std::none_of(p.refs.begin(), p.refs.end(), [&](const Ref &o) { return o.slot == r.slot; })) {
					p.refs.emplace_back();
					fill(p.refs.back(), r);
				}
			}
		Av1Ref me;
		me.valid = true;
		me.slot = p.setup.slot;
		me.pic = (int)s.pics.size();
		me.type = type, me.hint = i.OrderHint, me.w = fw, me.h = fh, me.uw = uw, me.rw = rw, me.rh = rh;
		me.id = i.current_frame_id;
		memcpy(me.saved, i.OrderHints, 8);
		memcpy(me.gm, p.gm.gm_params, sizeof me.gm);
		memcpy(me.rd, l.loop_filter_ref_deltas, 8);
		memcpy(me.md, l.loop_filter_mode_deltas, 2);
		me.sg = p.sg;
		me.showable = showable, me.noCdf = fl.disable_frame_end_update_cdf, me.segOn = fl.segmentation_enabled;
		fill(p.setup, me);
		for (int k = 0; k < 8; k++)
			if (i.refresh_frame_flags >> k & 1) ref[k] = me;
		if (show) {
			s.showList.push_back(me.pic);
			s.shown++;
		}
		i.pTileInfo = &p.ti, i.pQuantization = &p.qz, i.pSegmentation = &p.sg, i.pLoopFilter = &p.lf, i.pCDEF = &p.cd;
		i.pLoopRestoration = &p.lr, i.pGlobalMotion = &p.gm;
		s.pics.push_back(std::move(up));
		return &p;
	}

	void tiles(Pic &p, Bits b, const uint8_t *obu, size_t obuLen) {
		const int n = p.ti.TileCols * p.ti.TileRows;
		int a = 0, e = n - 1;
		if (n > 1 && b.u1()) {
			a = (int)b.u(p.tileBits);
			e = (int)b.u(p.tileBits);
		}
		b.align();
		size_t o = b.pos / 8;
		const size_t base = p.data.size();
		p.data.insert(p.data.end(), obu, obu + obuLen);
		for (int i = a; i <= e; i++) {
			size_t sz = obuLen - o;
			if (i != e) {
				sz = 0;
				const int nb = p.ti.tile_size_bytes_minus_1 + 1;
				for (int k = 0; k < nb; k++) sz |= (size_t)obu[o + (size_t)k] << (8 * k);
				sz++;
				o += (size_t)nb;
			}
			if (o + sz > obuLen) DIE("tile past the end of its OBU");
			p.offs.push_back((uint32_t)(base + o));
			p.sizes.push_back((uint32_t)sz);
			o += sz;
		}
	}

	void unit(const Nal &u) {
		Pic *open = nullptr;
		for (size_t o = 0; o < u.n;) {
			Bits h(u.p + o, u.n - o);
			h.u1();
			const int type = (int)h.u(4);
			const bool ext = h.u1(), hasSize = h.u1();
			h.u1();
			int tid = 0, sid = 0;
			if (ext) tid = (int)h.u(3), sid = (int)h.u(2), h.u(3);
			size_t len = 0;
			if (hasSize) {
				for (int k = 0; k < 8; k++) {
					const uint32_t v = h.u(8);
					len |= (size_t)(v & 127) << (7 * k);
					if (!(v & 128)) break;
				}
			} else {
				len = u.n - o - h.pos / 8;
			}
			const uint8_t *d = u.p + o + h.pos / 8;
			if (d + len > u.p + u.n) DIE("OBU past the end");
			o += h.pos / 8 + len;
			Bits b(d, len);
			if (type == 1) sequence(b);
			if (type == 3 || type == 6) {
				Pic *np = frame(b, tid, sid);
				if (type == 6) {
					if (!np) DIE("OBU_FRAME with show_existing_frame");
					b.align();
					tiles(*np, b, d, len);
				}
				if (np) open = np;
			}
			if (type == 4) {
				if (!open) DIE("tile group without a frame header");
				tiles(*open, b, d, len);
			}
			NEED(type != 8, "tile lists");
		}
	}
};

static void parseAv1(const Bytes &f, Stream &s)
{
	s.op = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
	Av1 a(s);
	for (const Nal &u : splitIvf(f)) a.unit(u);
	for (auto &p : s.pics)
		if (p->offs.size() != (size_t)p->ti.TileCols * p->ti.TileRows) DIE("missing tiles");
}

// ---- VP9 ---------------------------------------------------------------------------------------------------------------

static void parseVp9(const Bytes &f, Stream &s)
{
	s.op = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
	s.slots = 9;
	struct R { bool valid; int slot, pic; } ref[8] = {};
	int8_t rd[4] = {1, 0, -1, -1}, md[2] = {0, 0};   // these persist from frame to frame
	StdVideoVP9Segmentation seg{};
	bool segOn = false, lastShow = false, lastIntraOnly = false;
	int lastW = 0, lastH = 0;
	auto one = [&](const uint8_t *d, size_t n) {
		Bits b(d, n);
		if (b.u(2) != 2) DIE("VP9 frame marker");
		int prof = (int)b.u1();
		prof |= (int)b.u1() << 1;
		NEED(prof == 0 || prof == 2, "VP9 4:4:4 profiles");
		if (b.u1()) {
			const int k = (int)b.u(3);
			if (!ref[k].valid) DIE("show_existing_frame of an empty slot");
			s.showList.push_back(ref[k].pic);
			s.shown++;
			lastShow = true;
			return;
		}
		auto up = std::make_unique<Pic>();
		Pic &p = *up;
		auto &i = p.p9;
		const bool key = !b.u1(), show = b.u1(), er = b.u1();
		i.profile = (StdVideoVP9Profile)prof;
		i.frame_type = key ? STD_VIDEO_VP9_FRAME_TYPE_KEY : STD_VIDEO_VP9_FRAME_TYPE_NON_KEY;
		i.flags.show_frame = show;
		i.flags.error_resilient_mode = er;
		auto sync = [&] { if (b.u(24) != 0x498342) DIE("VP9 sync code"); };
		auto color = [&] {
			s.bits = prof >= 2 ? (b.u1() ? 12 : 10) : 8;
			NEED(s.bits != 12, "VP9 12-bit");
			p.cc9.color_space = (StdVideoVP9ColorSpace)b.u(3);
			NEED(p.cc9.color_space != 7, "VP9 RGB");
			p.cc9.flags.color_range = b.u1();
		};
		auto size = [&] {
			p.w = (int)b.u(16) + 1;
			p.h = (int)b.u(16) + 1;
		};
		auto render = [&] { if (b.u1()) b.u(32); };
		int ri[3] = {0, 0, 0};
		bool intraOnly = false;
		if (key) {
			sync();
			color();
			i.refresh_frame_flags = 0xff;
			size();
			render();
		} else {
			intraOnly = show ? false : (bool)b.u1();
			i.reset_frame_context = er ? 0 : (uint8_t)b.u(2);
			if (intraOnly) {
				sync();
				if (prof > 0) color();
				i.refresh_frame_flags = (uint8_t)b.u(8);
				size();
				render();
			} else {
				i.refresh_frame_flags = (uint8_t)b.u(8);
				for (int k = 0; k < 3; k++) {
					ri[k] = (int)b.u(3);
					if (b.u1()) i.ref_frame_sign_bias_mask |= (uint8_t)(1 << (k + 1));
					if (!ref[ri[k]].valid) DIE("VP9 reference to an empty slot");
				}
				bool found = false;
				for (int k = 0; k < 3 && !found; k++)
					if ((found = b.u1())) {
						p.w = s.pics[(size_t)ref[ri[k]].pic]->w;
						p.h = s.pics[(size_t)ref[ri[k]].pic]->h;
					}
				if (!found) size();
				render();
				i.flags.allow_high_precision_mv = b.u1();
				static const StdVideoVP9InterpolationFilter m[4] = {
					STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SMOOTH, STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP,
					STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SHARP, STD_VIDEO_VP9_INTERPOLATION_FILTER_BILINEAR};
				i.interpolation_filter = b.u1() ? STD_VIDEO_VP9_INTERPOLATION_FILTER_SWITCHABLE : m[b.u(2)];
			}
		}
		p.intra = key || intraOnly;
		i.flags.intra_only = intraOnly;
		if (!s.cw) s.cw = s.w = p.w, s.ch = s.h = p.h;
		NEED(p.w == s.cw && p.h == s.ch, "VP9 frame size changes");
		p.cc9.BitDepth = (uint8_t)s.bits;
		p.cc9.subsampling_x = p.cc9.subsampling_y = 1;
		if (!er) {
			i.flags.refresh_frame_context = b.u1();
			i.flags.frame_parallel_decoding_mode = b.u1();
		} else {
			i.flags.frame_parallel_decoding_mode = 1;
		}
		i.frame_context_idx = (uint8_t)b.u(2);
		if (p.intra || er) {
			const int8_t dr[4] = {1, 0, -1, -1};
			memcpy(rd, dr, 4);
			memset(md, 0, 2);
			seg = {};
			i.frame_context_idx = 0;
		}
		i.flags.UsePrevFrameMvs = !er && p.w == lastW && p.h == lastH && lastShow && !lastIntraOnly;
		auto sm = [&](int c) { const int v = (int)b.u(c); return b.u1() ? -v : v; };   // VP9 su(n): magnitude, then sign
		auto &l = p.lf9;
		l.loop_filter_level = (uint8_t)b.u(6);
		l.loop_filter_sharpness = (uint8_t)b.u(3);
		if ((l.flags.loop_filter_delta_enabled = b.u1()) && (l.flags.loop_filter_delta_update = b.u1())) {
			for (int k = 0; k < 4; k++)
				if (b.u1()) l.update_ref_delta |= (uint8_t)(1 << k), rd[k] = (int8_t)sm(6);
			for (int k = 0; k < 2; k++)
				if (b.u1()) l.update_mode_delta |= (uint8_t)(1 << k), md[k] = (int8_t)sm(6);
		}
		memcpy(l.loop_filter_ref_deltas, rd, 4);
		memcpy(l.loop_filter_mode_deltas, md, 2);
		auto dq = [&]() -> int8_t { return b.u1() ? (int8_t)sm(4) : (int8_t)0; };
		i.base_q_idx = (uint8_t)b.u(8);
		i.delta_q_y_dc = dq();
		i.delta_q_uv_dc = dq();
		i.delta_q_uv_ac = dq();
		segOn = b.u1();
		i.flags.segmentation_enabled = segOn;
		seg.flags = {};
		if (segOn) {
			if ((seg.flags.segmentation_update_map = b.u1())) {
				for (auto &x : seg.segmentation_tree_probs) x = b.u1() ? (uint8_t)b.u(8) : 255;
				seg.flags.segmentation_temporal_update = b.u1();
				for (auto &x : seg.segmentation_pred_prob) x = seg.flags.segmentation_temporal_update && b.u1() ? (uint8_t)b.u(8) : 255;
			}
			if ((seg.flags.segmentation_update_data = b.u1())) {
				seg.flags.segmentation_abs_or_delta_update = b.u1();
				static const int fb[4] = {8, 6, 2, 0};
				for (int g = 0; g < 8; g++) {
					seg.FeatureEnabled[g] = 0;
					for (int k = 0; k < 4; k++) {
						seg.FeatureData[g][k] = 0;
						if (!b.u1()) continue;
						seg.FeatureEnabled[g] |= (uint8_t)(1 << k);
						int v = (int)b.u(fb[k]);
						if (k < 2 && b.u1()) v = -v;
						seg.FeatureData[g][k] = (int16_t)v;
					}
				}
			}
		}
		p.sg9 = seg;
		const int sb64 = (((p.w + 7) >> 3) + 7) >> 3;
		int mn = 0, mx = 1;
		while ((64 << mn) < sb64) mn++;
		while ((sb64 >> mx) >= 4) mx++;
		mx--;
		int tc = mn;
		while (tc < mx && b.u1()) tc++;
		i.tile_cols_log2 = (uint8_t)tc;
		i.tile_rows_log2 = (uint8_t)b.u1();
		if (i.tile_rows_log2) i.tile_rows_log2 += (uint8_t)b.u1();
		const uint32_t hdr = b.u(16);
		b.align();
		p.data.assign(d, d + n);
		p.k9.uncompressedHeaderOffset = 0;
		p.k9.compressedHeaderOffset = (uint32_t)(b.pos / 8);
		p.k9.tilesOffset = p.k9.compressedHeaderOffset + hdr;
		uint32_t used = 0;
		for (const R &r : ref)
			if (r.valid) used |= 1u << r.slot;
		p.setup.slot = freeSlot(used, 9);
		for (int k = 0; k < 3; k++) p.k9.referenceNameSlotIndices[k] = -1;
		if (!p.intra)
			for (int k = 0; k < 3; k++) {
				const int sl = ref[ri[k]].slot;
				p.k9.referenceNameSlotIndices[k] = sl;
				if (std::none_of(p.refs.begin(), p.refs.end(), [&](const Ref &o) { return o.slot == sl; })) {
					p.refs.emplace_back();
					p.refs.back().slot = sl;
				}
			}
		for (int k = 0; k < 8; k++)
			if (i.refresh_frame_flags >> k & 1) ref[k] = {true, p.setup.slot, (int)s.pics.size()};
		if (show) {
			s.showList.push_back((int)s.pics.size());
			s.shown++;
		}
		lastShow = show, lastIntraOnly = intraOnly, lastW = p.w, lastH = p.h;
		i.pColorConfig = &p.cc9, i.pLoopFilter = &p.lf9, i.pSegmentation = &p.sg9;
		s.pics.push_back(std::move(up));
	};
	for (const Nal &u : splitIvf(f)) {
		const uint8_t last = u.p[u.n - 1];
		if ((last & 0xe0) == 0xc0) {   // superframe index
			const int cnt = (last & 7) + 1, mag = (last >> 3 & 3) + 1;
			const size_t ix = (size_t)(2 + mag * cnt);
			if (u.n >= ix && u.p[u.n - ix] == last) {
				const uint8_t *q = u.p + u.n - ix + 1;
				size_t o = 0;
				for (int k = 0; k < cnt; k++) {
					size_t sz = 0;
					for (int m = 0; m < mag; m++) sz |= (size_t)*q++ << (8 * m);
					if (o + sz > u.n) DIE("superframe");
					if (sz) one(u.p + o, sz);
					o += sz;
				}
				continue;
			}
		}
		one(u.p, u.n);
	}
}

// File type by content: IVF AV01 / VP90, else Annex B (H.265 when the first NAL is a VPS)
static void parseFile(const Bytes &f, Stream &s)
{
	if (f.size() > 32 && !memcmp(f.data(), "DKIF", 4)) {
		if (!memcmp(&f[8], "AV01", 4)) parseAv1(f, s);
		else if (!memcmp(&f[8], "VP90", 4)) parseVp9(f, s);
		else DIE("IVF codec");
	} else {
		const auto n = splitNals(f);
		if (n.empty() || n[0].n < 4) DIE("no NAL units");
		if ((n[0].p[0] >> 1 & 63) == 32 && n[0].p[1] == 1) parseH265(f, s);
		else parseH264(f, s);
	}
	if (s.pics.empty()) DIE("no pictures");
	for (size_t i = 0; i < s.showList.size(); i++) s.pics[(size_t)s.showList[i]]->out.push_back((int)i);
}

// The pointers between a picture's structures, set once nothing moves any more
static void linkPic(const Stream &s, Pic &p)
{
	auto link = [&](Ref &r) {
		r.v4 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR, nullptr, &r.s4};
		r.v5 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR, nullptr, &r.s5};
		r.v1 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR, nullptr, &r.s1};
	};
	for (Ref &r : p.refs) link(r);
	link(p.setup);
	p.k4.pStdPictureInfo = &p.p4, p.k4.sliceCount = (uint32_t)p.offs.size(), p.k4.pSliceOffsets = p.offs.data();
	p.k5.pStdPictureInfo = &p.p5, p.k5.sliceSegmentCount = (uint32_t)p.offs.size(), p.k5.pSliceSegmentOffsets = p.offs.data();
	p.k1.pStdPictureInfo = &p.p1, p.k1.tileCount = (uint32_t)p.offs.size(), p.k1.pTileOffsets = p.offs.data(), p.k1.pTileSizes = p.sizes.data();
	p.k9.pStdPictureInfo = &p.p9;
	p.info = s.op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR ? (const void *)&p.k4
	         : s.op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR ? (const void *)&p.k5
	         : s.op == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR ? (const void *)&p.k1 : (const void *)&p.k9;
}

static const void *slotInfo(const Stream &s, const Ref &r)
{
	return s.op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR ? (const void *)&r.v4
	       : s.op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR ? (const void *)&r.v5
	       : s.op == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR ? (const void *)&r.v1 : nullptr;
}
