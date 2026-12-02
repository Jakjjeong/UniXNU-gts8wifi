/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Galaxy Tab S8 (Adreno 730) HFI startup tables, after sheng's ShengGmuVotes.c. GPU levels: the X700 device tree's
 * qcom,gpu-pwrlevels (single bin, 818 .. 220 MHz with RPMh levels 0x180 .. 0x38), ascending after the off entry. GMU
 * levels: Linux sm8450.dtsi's gmu OPPs, 200 MHz MIN_SVS (48) and 500 MHz SVS (128). ARC votes from the command DB's
 * gfx.lvl / mx.lvl / cx.lvl (no GMxC on SM8450). Bandwidth: Linux v6.12 a6xx_hfi.c a730_build_bw_table word for word,
 * with SH0 / MC0 / ACV / CN0 addresses from the command DB. */
#include "ShengGmuVotes.h"
static const struct {uint64_t hz;uint32_t level;} gpu_opps[]={
    {0,0},{220000000,0x38},{285000000,0x38},{317000000,0x40},{350000000,0x40},{421000000,0x50},{492000000,0x80},
    {545000000,0x90},{599000000,0xc0},{640000000,0xe0},{734000000,0x100},{791000000,0x140},{818000000,0x180}};
static const struct {uint64_t hz;uint32_t level;} gmu_opps[]={{0,0},{200000000,48},{500000000,128}};
static const uint32_t a730_ddr[12][3]={
    {0x40000000,0x40000000,0x40000000},{0x600002e8,0x600003d0,0x60000008},{0x6000068d,0x6000089a,0x60000008},
    {0x600007f2,0x60000a6e,0x60000008},{0x600009e5,0x60000cfd,0x60000008},{0x60000b29,0x60000ea6,0x60000008},
    {0x60001698,0x60001da8,0x60000008},{0x600018d2,0x60002093,0x60000008},{0x60001e66,0x600027e6,0x60000008},
    {0x600027c2,0x6000342f,0x60000008},{0x60002e71,0x60003cf5,0x60000008},{0x600030ae,0x60003fe5,0x60000008}};
AdrenoHfiStartupStatus Gts8GmuBuildStartup(const ShengGmuVoteInputs *in,AdrenoHfiStartupConfig *out,unsigned *stage)
{
    AdrenoHfiStartupConfig c={0};uint32_t votes[16],levels[16];
    const unsigned ngpu=sizeof(gpu_opps)/sizeof(gpu_opps[0]),ngmu=sizeof(gmu_opps)/sizeof(gmu_opps[0]);
    *stage=1;
    if(!in || !out || in->gmxc_present)return AdrenoHfiStartupInvalid;
    for(unsigned i=0;i<ngpu;++i)levels[i]=gpu_opps[i].level;
    *stage=2;
    if(AdrenoHfiArcVotes(levels,ngpu,in->gfx.data,in->gfx.bytes,in->mx.data,in->mx.bytes,votes,16))return AdrenoHfiStartupInvalid;
    c.gpu_count=ngpu;
    for(unsigned i=0;i<ngpu;++i)c.gpu[i]=(AdrenoHfiPerformanceLevel){gpu_opps[i].hz,votes[i]};
    for(unsigned i=0;i<ngmu;++i)levels[i]=gmu_opps[i].level;
    *stage=3;
    if(AdrenoHfiArcVotes(levels,ngmu,in->cx.data,in->cx.bytes,in->mx.data,in->mx.bytes,votes,16))return AdrenoHfiStartupInvalid;
    c.gmu_count=ngmu;
    for(unsigned i=0;i<ngmu;++i)c.gmu[i]=(AdrenoHfiPerformanceLevel){gmu_opps[i].hz,votes[i]};
    c.bandwidth_count=12;c.ddr_count=3;c.ddr_wait_mask=7;
    c.ddr_addresses[0]=in->sh0.address;c.ddr_addresses[1]=in->mc0.address;c.ddr_addresses[2]=in->acv.address;
    for(unsigned i=0;i<12;++i)for(unsigned j=0;j<3;++j)c.ddr_data[i][j]=a730_ddr[i][j];
    c.cnoc_count=1;c.cnoc_wait_mask=1;c.cnoc_addresses[0]=in->cn0_address;
    c.cnoc_data[0][0]=0x40000000;c.cnoc_data[1][0]=0x60000001;
    c.enable_ifpc=0;
    *stage=4;
    if(AdrenoHfiStartupValidate(&c))return AdrenoHfiStartupInvalid;
    *stage=5;*out=c;return AdrenoHfiStartupSuccess;
}
