#include "cbp_tagescl_64k.h"

TAGE64K::TAGE64K(void) {
  // All scalar members have default member initializers in the header and all
  // fixed-size tables are std::array members that default-initialize to zero,
  // so we only need to prepare the embedded speculative/predictor state and
  // run the predictor-specific reinit().
  Pstate.init();
  Sstate.init();
  reinit();
  // #ifdef PRINTSIZE
  // predictorsize ();
  // #endif
}

TAGE64K::~TAGE64K() = default;

TAGE64K& TAGE64K::operator=(const TAGE64K& other) {
  Im = other.Im;
  IGEHLA = other.IGEHLA;
  IMm = other.IMm;
  IMGEHLA = other.IMGEHLA;
  Gm = other.Gm;
  GGEHLA = other.GGEHLA;
  Pm = other.Pm;
  PGEHLA = other.PGEHLA;
  Lm = other.Lm;
  LGEHLA = other.LGEHLA;
  Sm = other.Sm;
  SGEHLA = other.SGEHLA;
  Tm = other.Tm;
  TGEHLA = other.TGEHLA;
  SizeTable = other.SizeTable;
  NOSKIP = other.NOSKIP;
  m = other.m;
  TB = other.TB;
  logg = other.logg;
  noskip_index = other.noskip_index;

  Pstate.THRES = other.Pstate.THRES;
  Pstate.LSUM = other.Pstate.LSUM;
  Pstate.predloop = other.Pstate.predloop;
  Pstate.LHIT = other.Pstate.LHIT;
  Pstate.LVALID = other.Pstate.LVALID;
  Pstate.pred_taken = other.Pstate.pred_taken;
  Pstate.tage_pred = other.Pstate.tage_pred;
  Pstate.pred_inter = other.Pstate.pred_inter;
  Pstate.LongestMatchPred = other.Pstate.LongestMatchPred;
  Pstate.HighConf = other.Pstate.HighConf;
  Pstate.MedConf = other.Pstate.MedConf;
  Pstate.LowConf = other.Pstate.LowConf;
  Pstate.HitBank = other.Pstate.HitBank;
  Pstate.alttaken = other.Pstate.alttaken;
  Pstate.AltConf = other.Pstate.AltConf;
  Pstate.AltBank = other.Pstate.AltBank;
  Pstate.on_path_ptghist = other.Pstate.on_path_ptghist;
  Pstate.on_path_phist = other.Pstate.on_path_phist;
  Pstate.GI = other.Pstate.GI;
  Pstate.GTAG = other.Pstate.GTAG;

  Sstate.ptghist = other.Sstate.ptghist;
  Sstate.phist = other.Sstate.phist;
  Sstate.GHIST = other.Sstate.GHIST;
  Sstate.ch_i = other.Sstate.ch_i;
  Sstate.ch_t = other.Sstate.ch_t;
  Sstate.WG = other.Sstate.WG;
  Sstate.WP = other.Sstate.WP;
  Sstate.ltable = other.Sstate.ltable;
  Sstate.ghist = other.Sstate.ghist;

  Bias = other.Bias;
  BiasSK = other.BiasSK;
  BiasBank = other.BiasBank;
#ifdef IMLI
  IMHIST = other.IMHIST;
  IMLIcount = other.IMLIcount;
#endif
  L_shist = other.L_shist;
  S_slhist = other.S_slhist;
  T_slhist = other.T_slhist;
  updatethreshold = other.updatethreshold;
  Pupdatethreshold = other.Pupdatethreshold;
  WL = other.WL;
  WS = other.WS;
  WT = other.WT;
  WI = other.WI;
  WIM = other.WIM;
  WB = other.WB;
  FirstH = other.FirstH;
  SecondH = other.SecondH;
  WITHLOOP = other.WITHLOOP;
  use_alt_on_na = other.use_alt_on_na;
  btable = other.btable;
  logg_tagged = other.logg_tagged;
  gtable_low = other.gtable_low;
  gtable_high = other.gtable_high;
  l2 = other.l2;
  l2_sets = other.l2_sets;
  l2_assoc = other.l2_assoc;
  l2_clock = other.l2_clock;
  gtable[1] = gtable_low.data();
  gtable[BORN] = gtable_high.data();
  for (int i = BORN + 1; i <= NHIST; i++)
    gtable[i] = gtable[BORN];
  for (int i = 2; i <= BORN - 1; i++)
    gtable[i] = gtable[1];
  TICK = other.TICK;
  branch_id = other.branch_id;
  Seed = other.Seed;

  // no need to copy checkpoints and predictor_states
  tage_component = other.tage_component;
  tage_component_inter = other.tage_component_inter;
  tage_component_tage = other.tage_component_tage;
  tage_component_alt = other.tage_component_alt;
  tage_used_alt = other.tage_used_alt;

  return *this;
}

// Pushed history bits since the oldest live checkpoint: beyond HISTBUFFERLENGTH - MAXHIST a push overwrites a bit
// its restore reads (only the pointer is checkpointed), so stop predicting one FT's worth of bits before that
int TAGE64K::BitsSinceOldestCheckpoint() const {
  return checkpoints.empty() ? 0 : checkpoints.begin()->state.ptghist - Sstate.ptghist;
}

uns8 TAGE64K::IsFull(void) {
  return BitsSinceOldestCheckpoint() > HISTBUFFERLENGTH - MAXHIST - 256;
}

void TAGE64K::reinit() {
  m[1] = MINHIST;
  m[NHIST / 2] = MAXHIST;
  for (int i = 2; i <= NHIST / 2; i++) {
    m[i] = (int)(((double)MINHIST *
                  pow((double)(MAXHIST) / (double)MINHIST, (double)(i - 1) / (double)(((NHIST / 2) - 1)))) +
                 0.5);
    //      fprintf(stderr, "(%d %d)", m[i],i);
  }
  for (int i = 1; i <= NHIST; i++) {
    NOSKIP[i] = ((i - 1) & 1) || ((i >= BORNINFASSOC) & (i < BORNSUPASSOC));
  }

  // just eliminate some extra tables (very very marginal)
  // Author removed4 entries manually, set MANUAL_OMIT 4 to specify the entries to be omitted
  NOSKIP[4] = 0;
  NOSKIP[NHIST - 2] = 0;
  NOSKIP[8] = 0;
  NOSKIP[NHIST - 6] = 0;

  // Since the entry of global Pstate and the entry of checkpoint have different size,
  // we need to map the index of NOSKIP to the index of Pstate and checkpoint
  int idx_n = 0;
  for (int i = 0; i <= NHIST; i++) {
    if (NOSKIP[i])
      noskip_index[i] = idx_n++;
    else
      noskip_index[i] = -1;
  }
  ASSERTM(0, idx_n == NOSKIPCNT, "incorrect idx_n: %d", idx_n);

  for (int i = NHIST; i > 1; i--) {
    m[i] = m[(i + 1) / 2];
  }
  logg_tagged = LOGG + TAGE_SIZE_LOG_SCALE;
  ASSERTM(0, logg_tagged <= 20, "tage_size_log_scale too large: %u\n", TAGE_SIZE_LOG_SCALE);
  for (int i = 1; i <= NHIST; i++) {
    TB[i] = TBITS + 4 * (i >= BORN);
    logg[i] = logg_tagged;
  }

  gtable_low.assign(NBANKLOW * (1 << logg_tagged), cbp64_gentry{});
  SizeTable[1] = NBANKLOW * (1 << logg_tagged);

  gtable_high.assign(NBANKHIGH * (1 << logg_tagged), cbp64_gentry{});
  SizeTable[BORN] = NBANKHIGH * (1 << logg_tagged);

  L2Init();

  gtable[1] = gtable_low.data();
  gtable[BORN] = gtable_high.data();
  for (int i = BORN + 1; i <= NHIST; i++)
    gtable[i] = gtable[BORN];
  for (int i = 2; i <= BORN - 1; i++)
    gtable[i] = gtable[1];
  btable.assign(1 << LOGB, cbp64_bentry{});

  for (int i = 1; i <= NHIST; i++) {
    Sstate.ch_i[i].init(m[i], (logg[i]));
    Sstate.ch_t[0][i].init(Sstate.ch_i[i].OLENGTH, TB[i]);
    Sstate.ch_t[1][i].init(Sstate.ch_i[i].OLENGTH, TB[i] - 1);
  }
  if (TAGESCL64KB_LOOP) {
    Pstate.LVALID = false;
    WITHLOOP = -1;
  }

  TICK = 0;
  Sstate.phist = 0;
  Seed = 0;

  for (int i = 0; i < HISTBUFFERLENGTH; i++)
    Sstate.ghist[i] = 0;
  Sstate.ptghist = 0;
  updatethreshold = 35 << 3;

  for (int i = 0; i < (1 << LOGSIZEUP); i++)
    Pupdatethreshold[i] = 0;
  for (int i = 0; i < GNB; i++)
    Sstate.GGEHL[i] = &GGEHLA[i][0];
  for (int i = 0; i < LNB; i++)
    LGEHL[i] = &LGEHLA[i][0];

  for (int i = 0; i < GNB; i++)
    for (int j = 0; j < ((1 << LOGGNB) - 1); j++) {
      if (!(j & 1)) {
        Sstate.GGEHL[i][j] = -1;
      }
    }
  for (int i = 0; i < LNB; i++)
    for (int j = 0; j < ((1 << LOGLNB) - 1); j++) {
      if (!(j & 1)) {
        LGEHL[i][j] = -1;
      }
    }

  for (int i = 0; i < SNB; i++)
    SGEHL[i] = &SGEHLA[i][0];
  for (int i = 0; i < TNB; i++)
    TGEHL[i] = &TGEHLA[i][0];
  for (int i = 0; i < PNB; i++)
    Sstate.PGEHL[i] = &PGEHLA[i][0];
#ifdef IMLI
#ifdef IMLIOH
  for (int i = 0; i < FNB; i++)
    FGEHL[i] = &FGEHLA[i][0];

  for (int i = 0; i < FNB; i++)
    for (int j = 0; j < ((1 << LOGFNB) - 1); j++) {
      if (!(j & 1)) {
        FGEHL[i][j] = -1;
      }
    }
#endif
  for (int i = 0; i < INB; i++)
    IGEHL[i] = &IGEHLA[i][0];
  for (int i = 0; i < INB; i++)
    for (int j = 0; j < ((1 << LOGINB) - 1); j++) {
      if (!(j & 1)) {
        IGEHL[i][j] = -1;
      }
    }
  for (int i = 0; i < IMNB; i++)
    IMGEHL[i] = &IMGEHLA[i][0];
  for (int i = 0; i < IMNB; i++)
    for (int j = 0; j < ((1 << LOGIMNB) - 1); j++) {
      if (!(j & 1)) {
        IMGEHL[i][j] = -1;
      }
    }

#endif
  for (int i = 0; i < SNB; i++)
    for (int j = 0; j < ((1 << LOGSNB) - 1); j++) {
      if (!(j & 1)) {
        SGEHL[i][j] = -1;
      }
    }
  for (int i = 0; i < TNB; i++)
    for (int j = 0; j < ((1 << LOGTNB) - 1); j++) {
      if (!(j & 1)) {
        TGEHL[i][j] = -1;
      }
    }
  for (int i = 0; i < PNB; i++)
    for (int j = 0; j < ((1 << LOGPNB) - 1); j++) {
      if (!(j & 1)) {
        Sstate.PGEHL[i][j] = -1;
      }
    }

  for (int i = 0; i < (1 << LOGB); i++) {
    btable[i].pred = 0;
    btable[i].hyst = 1;
  }

  for (int j = 0; j < (1 << LOGBIAS); j++) {
    switch (j & 3) {
      case 0:
        BiasSK[j] = -8;
        break;
      case 1:
        BiasSK[j] = 7;
        break;
      case 2:
        BiasSK[j] = -32;

        break;
      case 3:
        BiasSK[j] = 31;
        break;
    }
  }
  for (int j = 0; j < (1 << LOGBIAS); j++) {
    switch (j & 3) {
      case 0:
        Bias[j] = -32;

        break;
      case 1:
        Bias[j] = 31;
        break;
      case 2:
        Bias[j] = -1;
        break;
      case 3:
        Bias[j] = 0;
        break;
    }
  }
  for (int j = 0; j < (1 << LOGBIAS); j++) {
    switch (j & 3) {
      case 0:
        BiasBank[j] = -32;

        break;
      case 1:
        BiasBank[j] = 31;
        break;
      case 2:
        BiasBank[j] = -1;
        break;
      case 3:
        BiasBank[j] = 0;
        break;
    }
  }
  for (int i = 0; i < SIZEUSEALT; i++) {
    use_alt_on_na[i] = 0;
  }
  for (int i = 0; i < (1 << LOGSIZEUPS); i++) {
    Sstate.WG[i] = 7;
    Sstate.WP[i] = 7;
    WL[i] = 7;
    WS[i] = 7;
    WT[i] = 7;
    WI[i] = 7;
    WIM[i] = 7;
    WB[i] = 4;
  }
  for (int i = 0; i < NLOCAL; i++) {
    L_shist[i] = 0;
  }
  for (int i = 0; i < NSECLOCAL; i++) {
    S_slhist[i] = 0;
  }
  TICK = 0;
  Sstate.GHIST = 0;
  Pstate.on_path_phist = 0;
  Pstate.on_path_ptghist = 0;
  branch_id = 0;

  tage_component = TAGE_BASE;
  tage_component_alt = TAGE_BASE;
}

// the index functions for the tagged tables uses path history as in the OGEHL predictor
// F serves to mix path history: not very important impact

int TAGE64K::F(long long A, int size, int bank) {
  int A1, A2;
  A = A & ((1 << size) - 1);
  A1 = (A & ((1 << logg[bank]) - 1));
  A2 = (A >> logg[bank]);

  if (bank < logg[bank])
    A2 = ((A2 << bank) & ((1 << logg[bank]) - 1)) + (A2 >> (logg[bank] - bank));
  A = A1 ^ A2;
  if (bank < logg[bank])
    A = ((A << bank) & ((1 << logg[bank]) - 1)) + (A >> (logg[bank] - bank));
  return (A);
}

// gindex computes a full hash of PC, ghist and phist
int TAGE64K::gindex(unsigned int PC, int bank, long long hist, cbp64_folded_history* ch_i) {
  int index;
  int M = (m[bank] > PHISTWIDTH) ? PHISTWIDTH : m[bank];
  index = PC ^ (PC >> (abs(logg[bank] - bank) + 1)) ^ ch_i[bank].comp ^ F(hist, M, bank);

  return (index & ((1 << (logg[bank])) - 1));
}

//  tag computation
uint16_t TAGE64K::gtag(unsigned int PC, int bank, cbp64_folded_history* ch0, cbp64_folded_history* ch1) {
  int tag = (PC) ^ ch0[bank].comp ^ (ch1[bank].comp << 1);
  return (tag & ((1 << (TB[bank])) - 1));
}

// up-down saturating counter
void TAGE64K::ctrupdate(int8_t& ctr, bool taken, int nbits) {
  if (taken) {
    if (ctr < ((1 << (nbits - 1)) - 1))
      ctr++;
  } else {
    if (ctr > -(1 << (nbits - 1)))
      ctr--;
  }
}

#define GET_BI(PC) ((PC ^ (PC >> 2)) & ((1 << LOGB) - 1))
bool TAGE64K::getbim(UINT64 PC) {
  int BI = GET_BI(PC);
  int8_t BIM = (btable[BI].pred << 1) + (btable[BI >> HYSTSHIFT].hyst);

  Pstate.HighConf = (BIM == 0) || (BIM == 3);
  Pstate.LowConf = !Pstate.HighConf;
  Pstate.AltConf = Pstate.HighConf;
  Pstate.MedConf = false;
  return (btable[BI].pred > 0);
}

void TAGE64K::baseupdate(bool Taken, UINT64 PC) {
  int BI = GET_BI(PC);
  int8_t BIM = (btable[BI].pred << 1) + (btable[BI >> HYSTSHIFT].hyst);
  int inter = BIM;
  if (Taken) {
    if (inter < 3)
      inter += 1;
  } else if (inter > 0)
    inter--;
  btable[BI].pred = inter >> 1;
  btable[BI >> HYSTSHIFT].hyst = (inter & 1);
};

// just a simple pseudo random number generator: use available information
//  to allocate entries  in the loop predictor
int TAGE64K::MYRANDOM(long long on_path_phist, int on_path_ptghist, bool off_path) {
  if (RANDOM_DETERMINISTIC && off_path)
    return Seed;

  long long phist = (RANDOM_DETERMINISTIC) ? on_path_phist : Sstate.phist;
  int ptghist = (RANDOM_DETERMINISTIC) ? on_path_ptghist : Sstate.ptghist;

  Seed++;
  Seed ^= phist;
  Seed = (Seed >> 21) + (Seed << 11);
  Seed ^= ptghist;
  Seed = (Seed >> 10) + (Seed << 22);
  return (Seed);
};

void TAGE64K::SavePredictorStates(Counter key) {
  if (RANDOM_DETERMINISTIC) {
    Pstate.on_path_phist = Sstate.phist;
    Pstate.on_path_ptghist = Sstate.ptghist;
  }
  if (SPEC_LEVEL == BP_PRED_ON)
    return;

  auto& key_index = predictor_states.get<0>();  // Get the key index
  auto it = key_index.find(key);
  assert(it == key_index.end());

  PredictorStates state(true);
  // LOOP
  if (TAGESCL64KB_LOOP) {
    state.LHIT = Pstate.LHIT;
    state.LVALID = Pstate.LVALID;
    state.predloop = Pstate.predloop;
    state.LI = Pstate.LI;
    state.LIB = Pstate.LIB;
    state.LTAG = Pstate.LTAG;
  }
  // SC
  if (TAGESCL64KB_SC) {
    state.THRES = Pstate.THRES;
    state.LSUM = Pstate.LSUM;
    state.L_hist = Pstate.L_hist;
    state.S_hist = Pstate.S_hist;
    state.T_hist = Pstate.T_hist;
    state.IM_hist = Pstate.IM_hist;
    state.IMLI_cnt = Pstate.IMLI_cnt;
  }
  // TAGE
  if (TAGESCL64KB_ALT) {
    state.alttaken = Pstate.alttaken;
    state.AltConf = Pstate.AltConf;
    state.AltBank = Pstate.AltBank;
    assert(NOSKIP[state.AltBank] || state.AltBank == 0);
  }
  state.tage_pred = Pstate.tage_pred;
  state.pred_inter = Pstate.pred_inter;
  state.pred_taken = Pstate.pred_taken;
  state.LongestMatchPred = Pstate.LongestMatchPred;
  state.HighConf = Pstate.HighConf;
  state.MedConf = Pstate.MedConf;
  state.LowConf = Pstate.LowConf;
  state.HitBank = Pstate.HitBank;
  if (RANDOM_DETERMINISTIC) {
    state.on_path_phist = Pstate.on_path_phist;
    state.on_path_ptghist = Pstate.on_path_ptghist;
  }
  assert(NOSKIP[state.HitBank] || state.HitBank == 0);  // HitBank should be valid or 0
  int8_t j = 0;
  for (int i = 0; i <= NHIST; i++) {
    if (NOSKIP[i]) {
      state.GI[j] = Pstate.GI[i];
      state.GTAG[j] = Pstate.GTAG[i];
      assert(state.GI[j] != -1);
      assert(noskip_index[i] != -1);
      j++;
    }
  }
  predictor_states.insert(PredictorEntry(key, std::move(state)));
  it = key_index.find(key);
  ASSERTM(0, it != key_index.end(), "it != key_index.end()");
}

Counter TAGE64K::KeyGeneration() {
  return ++branch_id;
}

void TAGE64K::RestorePredictorstates(Counter key) {
  auto& key_pindex = predictor_states.get<0>();
  auto pit = key_pindex.find(key);
  assert(pit != key_pindex.end());
  // LOOP
  if (TAGESCL64KB_LOOP) {
    Pstate.LHIT = pit->state.LHIT;
    Pstate.LVALID = pit->state.LVALID;
    Pstate.predloop = pit->state.predloop;
    Pstate.LI = pit->state.LI;
    Pstate.LIB = pit->state.LIB;
    Pstate.LTAG = pit->state.LTAG;
  }
  // SC
  if (TAGESCL64KB_SC) {
    Pstate.THRES = pit->state.THRES;
    Pstate.LSUM = pit->state.LSUM;
    Pstate.L_hist = pit->state.L_hist;
    Pstate.S_hist = pit->state.S_hist;
    Pstate.T_hist = pit->state.T_hist;
    Pstate.IM_hist = pit->state.IM_hist;
    Pstate.IMLI_cnt = pit->state.IMLI_cnt;
  }
  // TAGE
  Pstate.tage_pred = pit->state.tage_pred;
  Pstate.pred_inter = pit->state.pred_inter;
  Pstate.pred_taken = pit->state.pred_taken;
  Pstate.LongestMatchPred = pit->state.LongestMatchPred;
  if (TAGESCL64KB_ALT) {
    Pstate.alttaken = pit->state.alttaken;
    Pstate.AltConf = pit->state.AltConf;
    Pstate.AltBank = pit->state.AltBank;
  }
  Pstate.HitBank = pit->state.HitBank;
  Pstate.HighConf = pit->state.HighConf;
  Pstate.MedConf = pit->state.MedConf;
  Pstate.LowConf = pit->state.LowConf;
  // store only elements with NOSKIP
  int j = 0;
  for (int i = 0; i <= NHIST; i++) {
    if (NOSKIP[i]) {
      assert(noskip_index[i] >= 0);
      Pstate.GI[i] = pit->state.GI[j];
      Pstate.GTAG[i] = pit->state.GTAG[j];
      j++;
    }
  }
}

void TAGE64K::TakeCheckpoint(Counter key) {
  // Guard against checkpoint leaks: there should never be more checkpoints than ROB entries
  ASSERTM(0, checkpoints.size() < NODE_TABLE_SIZE, "TAGE Checkpoint leak\n");
  auto [entry, inserted] = checkpoints.emplace(key);
  assert(inserted);
  // Filled in place: the entry is ~7 KB, so building it outside cost two more copies per checkpoint
  Checkpoint& state = entry->state;
  // Copy scalar values
  state.ptghist = Sstate.ptghist;
  state.phist = Sstate.phist;
  // Copy folded histories - std::array supports direct element-wise assignment
  state.ch_i = Sstate.ch_i;
  state.ch_t = Sstate.ch_t;
  if (TAGESCL64KB_SC) {
    state.GHIST = Sstate.GHIST;
    state.gehl_undo_pos = gehl_undo_base + gehl_undo.size();
    state.WG = Sstate.WG;
    state.WP = Sstate.WP;
    state.IMHIST.assign(IMHIST.begin(), IMHIST.end());
    state.IMLIcount = IMLIcount;
    state.L_shist.assign(L_shist.begin(), L_shist.end());
    state.S_slhist.assign(S_slhist.begin(), S_slhist.end());
    state.T_slhist.assign(T_slhist.begin(), T_slhist.end());
  }
  if (TAGESCL64KB_LOOP)
    state.ltable = Sstate.ltable;
}

void TAGE64K::VerifyCheckpoint(Counter key) {
  auto& key_index = checkpoints.get<0>();  // Get the key index
  auto it = key_index.find(key);
  assert(it != key_index.end());
  // checkpoint states
  CompareCheckpoint(it->state);
  it = key_index.upper_bound(key);
  if (it != key_index.end())
    key_index.erase(it, key_index.end());
}

void TAGE64K::VerifyPredictorStates(Counter key) {
  auto& key_pindex = predictor_states.get<0>();
  auto pit = key_pindex.find(key);
  assert(pit != key_pindex.end());
  auto& mutable_state = const_cast<PredictorStates&>(pit->state);
  // predictor states
  ComparePredictor(mutable_state);
  pit = key_pindex.upper_bound(key);
  if (pit != key_pindex.end())
    key_pindex.erase(pit, key_pindex.end());
}

void TAGE64K::RestoreStates(Counter key, UINT64 PC, OpType optype, Flag is_conditional, Flag dir, UINT64 target) {
  // recover bp states
  if (SPEC_LEVEL < BP_PRED_ON_SPEC_UPDATE_S_ONOFF_N_ON)
    VerifyCheckpoint(key);
  else {
    RestoreCheckpoint(key);
    if (SPEC_LEVEL < BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON)
      return;
    if (is_conditional)
      SpecUpdateAtCond(PC, dir, false);
    SpecUpdate(PC, optype, dir, target);
    // The loop table is checkpointed, so a loop entry allocated for this mispredicted branch at execute would be
    // undone by this restore: allocate it here instead.
    if (is_conditional && TAGESCL64KB_LOOP)
      LoopUpdate(dir, (Pstate.pred_taken != dir), Pstate);
  }
}

void TAGE64K::RestoreCheckpoint(Counter key) {
  auto& key_index = checkpoints.get<0>();
  auto it = key_index.find(key);
  assert(it != key_index.end());  // Ensure the checkpoint exists
  // Restore global history
  Sstate.phist = it->state.phist;
  Sstate.ptghist = it->state.ptghist;
  // Restore folded histories - std::array supports direct element-wise assignment
  Sstate.ch_i = it->state.ch_i;
  Sstate.ch_t = it->state.ch_t;
  if (TAGESCL64KB_SC) {
    Sstate.GHIST = it->state.GHIST;
    assert(it->state.gehl_undo_pos >= gehl_undo_base);
    while (gehl_undo_base + gehl_undo.size() > it->state.gehl_undo_pos) {
      *gehl_undo.back().ctr = gehl_undo.back().old;
      gehl_undo.pop_back();
    }
    Sstate.WG = it->state.WG;
    Sstate.WP = it->state.WP;
    std::copy(it->state.IMHIST.begin(), it->state.IMHIST.end(), IMHIST.begin());
    IMLIcount = it->state.IMLIcount;
    std::copy(it->state.L_shist.begin(), it->state.L_shist.end(), L_shist.begin());
    std::copy(it->state.S_slhist.begin(), it->state.S_slhist.end(), S_slhist.begin());
    std::copy(it->state.T_slhist.begin(), it->state.T_slhist.end(), T_slhist.begin());
  }
  if (TAGESCL64KB_LOOP)
    Sstate.ltable = it->state.ltable;
  // Restore predictor states
  RestorePredictorstates(key);
  auto& key_pindex = predictor_states.get<0>();
  auto pit = key_pindex.upper_bound(key);
  it = key_index.upper_bound(key);
  if (pit != key_pindex.end())
    key_pindex.erase(pit, key_pindex.end());
  if (it != key_index.end())
    key_index.erase(it, key_index.end());
}

void TAGE64K::RetireCheckpoint(Counter key) {
  auto& key_index = checkpoints.get<0>();
  auto& key_pindex = predictor_states.get<0>();
  auto it = key_index.find(key);
  auto pit = key_pindex.find(key);
  // assert(it != key_index.end()); // key can be not exist
  assert(pit != key_pindex.end());  // Ensure the checkpoint exists
  if (it != key_index.end())
    key_index.erase(it);
  if (pit != key_pindex.end())
    key_pindex.erase(pit);
  // No live checkpoint can restore a write older than the oldest one
  const uint64_t keep = key_index.empty() ? gehl_undo_base + gehl_undo.size() : key_index.begin()->state.gehl_undo_pos;
  for (; gehl_undo_base < keep; gehl_undo_base++)
    gehl_undo.pop_front();
}

void TAGE64K::UpdateAddr(UINT64 PC, long long path_history, cbp64_folded_history* index, cbp64_folded_history* tag0,
                         cbp64_folded_history* tag1) {
  for (int i = 1; i <= NHIST; i += 2) {
    Pstate.GI[i] = gindex(PC, i, path_history, index);
    Pstate.GTAG[i] = gtag(PC, i, tag0, tag1);
    Pstate.GTAG[i + 1] = Pstate.GTAG[i];
    Pstate.GI[i + 1] = Pstate.GI[i] ^ (Pstate.GTAG[i] & ((1 << logg_tagged) - 1));
  }
  int T = (PC ^ (path_history & ((1 << m[BORN]) - 1))) % NBANKHIGH;
  for (int i = BORN; i <= NHIST; i++)
    if (NOSKIP[i]) {
      Pstate.GI[i] += (T << logg_tagged);
      T++;
      T = T % NBANKHIGH;
    }
  T = (PC ^ (path_history & ((1 << m[1]) - 1))) % NBANKLOW;
  for (int i = 1; i <= BORN - 1; i++)
    if (NOSKIP[i]) {
      Pstate.GI[i] += (T << logg_tagged);
      T++;
      T = T % NBANKLOW;
    }
}

//  TAGE PREDICTION: same code at fetch or retire time but the index and tags must recomputed
void TAGE64K::Tagepred(UINT64 PC) {
  Pstate.HitBank = 0;
  Pstate.AltBank = 0;
  UpdateAddr(PC, Sstate.phist, Sstate.ch_i.data(), Sstate.ch_t[0].data(), Sstate.ch_t[1].data());
  Pstate.alttaken = getbim(PC);
  Pstate.tage_pred = Pstate.alttaken;
  Pstate.LongestMatchPred = Pstate.alttaken;
  tage_component_tage = TAGE_BASE;
  if (TAGESCL64KB_ALT) {
    tage_component_alt = TAGE_BASE;
    tage_used_alt = false;
  }

  // Look for the bank with longest matching history
  for (int i = NHIST; i > 0; i--) {
    if (NOSKIP[i])
      if (gtable[i][Pstate.GI[i]].tag == Pstate.GTAG[i] &&
          (!TAGESCL64KB_PERFECT_TAG || gtable[i][Pstate.GI[i]].pc == PC)) {
        Pstate.HitBank = i;
        Pstate.LongestMatchPred = (gtable[Pstate.HitBank][Pstate.GI[Pstate.HitBank]].ctr >= 0);
        break;
      }
  }

  // Look for the alternate bank
  if (TAGESCL64KB_ALT) {
    for (int i = Pstate.HitBank - 1; i > 0; i--) {
      if (NOSKIP[i])
        if (gtable[i][Pstate.GI[i]].tag == Pstate.GTAG[i] &&
            (!TAGESCL64KB_PERFECT_TAG || gtable[i][Pstate.GI[i]].pc == PC)) {
          Pstate.AltBank = i;
          break;
        }
    }
  }
  // computes the prediction and the alternate prediction

  if (Pstate.HitBank > 0) {
    if (TAGESCL64KB_ALT) {
      if (Pstate.AltBank > 0) {
        Pstate.alttaken = (gtable[Pstate.AltBank][Pstate.GI[Pstate.AltBank]].ctr >= 0);
        Pstate.AltConf = (abs(2 * gtable[Pstate.AltBank][Pstate.GI[Pstate.AltBank]].ctr + 1) > 1);
        tage_component_alt =
            (Pstate.AltBank >= BORN) ? TAGE_LONG : TAGE_SHORT;  // tag hit at the longer history length: TAGE_LONG
      } else
        Pstate.alttaken = getbim(PC);
      // if the entry is recognized as a newly allocated entry and
      // USE_ALT_ON_NA is positive  use the alternate prediction
      bool Huse_alt_on_na = (use_alt_on_na[INDUSEALT(Pstate)] >= 0);
      if (!Huse_alt_on_na || (abs(2 * gtable[Pstate.HitBank][Pstate.GI[Pstate.HitBank]].ctr + 1) > 1)) {
        Pstate.tage_pred = Pstate.LongestMatchPred;
        tage_component_tage = (Pstate.HitBank >= BORN) ? TAGE_LONG : TAGE_SHORT;
      } else {
        Pstate.tage_pred = Pstate.alttaken;
        tage_component_tage = tage_component_alt;
        tage_used_alt = true;
      }
    } else if (abs(2 * gtable[Pstate.HitBank][Pstate.GI[Pstate.HitBank]].ctr + 1) > 1) {
      Pstate.tage_pred = Pstate.LongestMatchPred;
      tage_component_tage = (Pstate.HitBank >= BORN) ? TAGE_LONG : TAGE_SHORT;
    }

    Pstate.HighConf = (abs(2 * gtable[Pstate.HitBank][Pstate.GI[Pstate.HitBank]].ctr + 1) >= (1 << CWIDTH) - 1);
    Pstate.LowConf = (abs(2 * gtable[Pstate.HitBank][Pstate.GI[Pstate.HitBank]].ctr + 1) == 1);
    Pstate.MedConf = (abs(2 * gtable[Pstate.HitBank][Pstate.GI[Pstate.HitBank]].ctr + 1) == 5);
  }
}

// ---------------------------------------------------------------------------
// tage2l: second-level store of tagged entries
// ---------------------------------------------------------------------------
namespace {
std::vector<Counter> tage2l_stall_until_cycle;
bool tage2l_storage_printed = false;
}  // namespace

Counter tage2l_stall_until(uns proc_id) {
  return proc_id < tage2l_stall_until_cycle.size() ? tage2l_stall_until_cycle[proc_id] : 0;
}

void tage2l_clear_stall(uns proc_id) {
  if (proc_id < tage2l_stall_until_cycle.size())
    tage2l_stall_until_cycle[proc_id] = 0;
}

static void tage2l_set_stall(uns proc_id, Counter until) {
  if (tage2l_stall_until_cycle.size() <= proc_id)
    tage2l_stall_until_cycle.resize(proc_id + 1, 0);
  if (until > tage2l_stall_until_cycle[proc_id])
    tage2l_stall_until_cycle[proc_id] = until;
}

void TAGE64K::L2Init() {
  l2.clear();
  l2_sets = 0;
  l2_assoc = 0;
  l2_clock = 0;
  if (TAGE_L2_ENTRIES_LOG) {
    ASSERTM(0, TAGE_L2_ASSOC > 0 && (TAGE_L2_ASSOC & (TAGE_L2_ASSOC - 1)) == 0, "tage_l2_assoc must be a power of 2\n");
    ASSERTM(0, (1u << TAGE_L2_ENTRIES_LOG) >= TAGE_L2_ASSOC, "tage_l2_entries_log too small for tage_l2_assoc\n");
    l2_assoc = TAGE_L2_ASSOC;
    l2_sets = (1u << TAGE_L2_ENTRIES_LOG) / l2_assoc;
    l2.assign((size_t)l2_sets * l2_assoc, L2Entry{});
  }
  if (!tage2l_storage_printed) {
    tage2l_storage_printed = true;
    // storage accounting (bits); the simulation-only pc field is not counted
    const double low = (double)NBANKLOW * (1 << logg_tagged) * (CWIDTH + UWIDTH + TBITS);
    const double high = (double)NBANKHIGH * (1 << logg_tagged) * (CWIDTH + UWIDTH + TBITS + 4);
    double l2bits = 0;
    if (l2_sets) {
      // key = (low/high storage bit, first-level slot index, tag); the set index is implied
      const int slot_bits = (int)ceil(log2((double)NBANKHIGH * (1 << logg_tagged)));
      const int key_bits = 1 + slot_bits + TBITS + 4 - (int)log2((double)l2_sets);
      const int entry_bits = 1 /*valid*/ + CWIDTH + UWIDTH + key_bits + (int)log2((double)l2_assoc) /*LRU*/;
      l2bits = (double)l2_sets * l2_assoc * entry_bits;
    }
    fprintf(stderr,
            "tage64k storage: tagged L1 %.1f KB (log_scale %u, %d entries/bank) | L2 %.1f KB (%u sets x %u ways, "
            "latency %u)\n",
            (low + high) / 8192.0, TAGE_SIZE_LOG_SCALE, 1 << logg_tagged, l2bits / 8192.0, l2_sets, l2_assoc,
            TAGE_L2_LATENCY);
  }
}

// key of a first-level slot's content: which storage (low/high), physical slot, tag
static inline uint64_t tage2l_key(bool high, int slot, uint tag) {
  return ((uint64_t)high << 62) | ((uint64_t)(uint32_t)slot << 16) | (uint64_t)(tag & 0xffff);
}

uint32_t TAGE64K::L2Set(uint64_t key) const {
  uint64_t h = key * 0x9E3779B97F4A7C15ULL;
  h ^= h >> 29;
  h *= 0xBF58476D1CE4E5B9ULL;
  h ^= h >> 32;
  return (uint32_t)(h & (l2_sets - 1));
}

TAGE64K::L2Entry* TAGE64K::L2Find(uint64_t key) {
  L2Entry* set = &l2[(size_t)L2Set(key) * l2_assoc];
  for (uint32_t w = 0; w < l2_assoc; w++)
    if (set[w].valid && set[w].key == key)
      return &set[w];
  return nullptr;
}

void TAGE64K::L2Insert(uint64_t key, const cbp64_gentry& e) {
  L2Entry* set = &l2[(size_t)L2Set(key) * l2_assoc];
  L2Entry* victim = nullptr;
  for (uint32_t w = 0; w < l2_assoc; w++) {
    if (set[w].valid && set[w].key == key) {
      victim = &set[w];
      break;
    }
  }
  if (!victim) {
    for (uint32_t w = 0; w < l2_assoc; w++) {
      if (!set[w].valid) {
        victim = &set[w];
        break;
      }
      if (!victim || set[w].lru < victim->lru)
        victim = &set[w];
    }
    if (victim->valid)
      STAT_EVENT(0, TAGE2L_L2_EVICTIONS);
  }
  victim->valid = true;
  victim->key = key;
  victim->ctr = e.ctr;
  victim->u = e.u;
  victim->pc = e.pc;
  victim->lru = ++l2_clock;
}

// called before a first-level slot is overwritten by a new allocation
void TAGE64K::L2WriteBack(int bank, int slot, uint newtag) {
  if (!l2_sets)
    return;
  cbp64_gentry& e = gtable[bank][slot];
  const bool high = bank >= BORN;
  // the second level is exclusive: a stale copy of the entry being allocated is dropped
  if (L2Entry* stale = L2Find(tage2l_key(high, slot, newtag)))
    stale->valid = false;
  if (e.pc == 0 || e.tag == newtag)  // never allocated, or same key
    return;
  L2Insert(tage2l_key(high, slot, e.tag), e);
  STAT_EVENT(0, TAGE2L_WRITEBACKS);
}

// After a first-level lookup (Pstate filled by Tagepred), probe the second
// level for every component longer than the first-level provider and swap
// hits into the first level. Returns the number of promoted entries.
int TAGE64K::L2Promote(bool stat_on, uns proc_id) {
  int promoted = 0;
  for (int i = NHIST; i > Pstate.HitBank; i--) {
    if (!NOSKIP[i])
      continue;
    const int slot = Pstate.GI[i];
    cbp64_gentry& e = gtable[i][slot];
    if (e.tag == Pstate.GTAG[i])
      continue;  // cannot happen for i > HitBank, kept for safety
    const bool high = i >= BORN;
    if (stat_on)
      STAT_EVENT(proc_id, TAGE2L_L2_PROBES);
    L2Entry* hit = L2Find(tage2l_key(high, slot, Pstate.GTAG[i]));
    if (!hit)
      continue;
    if (stat_on)
      STAT_EVENT(proc_id, TAGE2L_L2_HITS);
    cbp64_gentry up;
    up.tag = Pstate.GTAG[i];
    up.ctr = hit->ctr;
    up.u = hit->u;
    up.pc = hit->pc;
    hit->valid = false;
    if (e.pc != 0)
      L2Insert(tage2l_key(high, slot, e.tag), e);
    e = up;
    promoted++;
  }
  return promoted;
}

bool TAGE64K::GetPrediction(UINT64 PC, int* bp_confidence, Op* op, uns bp_id) {
  if (!l2_sets)
    return GetPredictionImpl(PC, bp_confidence, op, true);

  const bool stat_on = !op->off_path;
  // first level only (the fast answer the front end follows first)
  const bool pred_l1 = GetPredictionImpl(PC, bp_confidence, op, false);
  const int promoted = L2Promote(stat_on, op->proc_id);
  // prediction with the second-level entries in place (the final answer)
  const bool pred = GetPredictionImpl(PC, bp_confidence, op, true);
  if (promoted) {
    if (stat_on)
      STAT_EVENT(op->proc_id, TAGE2L_PROMOTE_BRANCHES);
    if (pred != pred_l1) {
      STAT_EVENT(op->proc_id, stat_on ? TAGE2L_OVERRIDES : TAGE2L_OVERRIDES_OFFPATH);
      if (stat_on)
        STAT_EVENT(op->proc_id, pred == op->oracle_info.dir ? TAGE2L_OVERRIDE_CORRECT : TAGE2L_OVERRIDE_WRONG);
      if (TAGE_L2_LATENCY && bp_id == 0)
        tage2l_set_stall(op->proc_id, cycle_count + TAGE_L2_LATENCY);
    }
  }
  return pred;
}

// compute the prediction
bool TAGE64K::GetPredictionImpl(UINT64 PC, int* bp_confidence, Op* op, bool stats) {
  const bool stat_on = stats && !op->off_path;
  // computes the TAGE table addresses and the partial tags

  Tagepred(PC);
  Pstate.pred_taken = Pstate.tage_pred;
  tage_component = tage_component_tage;

  if (!TAGESCL64KB_SC) {
    if (stat_on && !op->off_path)
      STAT_EVENT(op->proc_id, TAGESCL_COMP_TAGE_BASE_CORRECT + (op->bp_pred_info->recovery_point == RECOVER_AT_EXEC) +
                                  tage_component * 2);
  }

  if (TAGESCL64KB_LOOP) {
    Pstate.predloop = getloop(PC);  // loop prediction
    Pstate.pred_taken = ((WITHLOOP >= 0) && (Pstate.LVALID)) ? Pstate.predloop : Pstate.pred_taken;
    tage_component = ((WITHLOOP >= 0) && (Pstate.LVALID))
                         ? TAGE_LOOP
                         : tage_component_tage;  // update STATUS to loop predictor or keep component level
  }

  Pstate.pred_inter = Pstate.pred_taken;
  tage_component_inter = tage_component;

  // Compute the SC prediction
  if (TAGESCL64KB_SC) {
    Pstate.LSUM = 0;

    if (TAGESCL64KB_SC_BIAS) {
      // integrate BIAS prediction
      int8_t ctr = Bias[INDBIAS(Pstate)];

      Pstate.LSUM += (2 * ctr + 1);
      ctr = BiasSK[INDBIASSK(Pstate)];
      Pstate.LSUM += (2 * ctr + 1);
      ctr = BiasBank[INDBIASBANK(Pstate)];
      Pstate.LSUM += (2 * ctr + 1);
#ifdef VARTHRES
      Pstate.LSUM = (1 + (WB[INDUPDS] >= 0)) * Pstate.LSUM;
#endif
    }
    // integrate the GEHL predictions
    Pstate.LSUM += Gpredict((PC << 1) + Pstate.pred_inter, Sstate.GHIST, Gm.data(), Sstate.GGEHL.data(), GNB, LOGGNB,
                            Sstate.WG.data());
    Pstate.LSUM += Gpredict(PC, Sstate.phist, Pm.data(), Sstate.PGEHL.data(), PNB, LOGPNB, Sstate.WP.data());
    Pstate.L_hist = L_shist[INDLOCAL];
    Pstate.S_hist = S_slhist[INDSLOCAL];
    Pstate.T_hist = T_slhist[INDTLOCAL];
    Pstate.IM_hist = IMHIST[IMLIcount];
    Pstate.IMLI_cnt = IMLIcount;
#ifdef LOCALH
    Pstate.LSUM += Gpredict(PC, L_shist[INDLOCAL], Lm.data(), LGEHL.data(), LNB, LOGLNB, WL.data());
#ifdef LOCALS
    Pstate.LSUM += Gpredict(PC, S_slhist[INDSLOCAL], Sm.data(), SGEHL.data(), SNB, LOGSNB, WS.data());
#endif
#ifdef LOCALT
    Pstate.LSUM += Gpredict(PC, T_slhist[INDTLOCAL], Tm.data(), TGEHL.data(), TNB, LOGTNB, WT.data());
#endif
#endif

#ifdef IMLI
    Pstate.LSUM += Gpredict(PC, IMHIST[(IMLIcount)], IMm.data(), IMGEHL.data(), IMNB, LOGIMNB, WIM.data());
    Pstate.LSUM += Gpredict(PC, IMLIcount, Im.data(), IGEHL.data(), INB, LOGINB, WI.data());
#endif
    bool SCPRED = (Pstate.LSUM >= 0);
    // just  an heuristic if the respective contribution of component groups can be multiplied by 2 or not
    Pstate.THRES = (updatethreshold >> 3) + Pupdatethreshold[INDUPD]
#ifdef VARTHRES
                   + 12 * ((WB[INDUPDS] >= 0) + (Sstate.WP[INDUPDS] >= 0)
#ifdef LOCALH
                           + (WS[INDUPDS] >= 0) + (WT[INDUPDS] >= 0) + (WL[INDUPDS] >= 0)
#endif
                           + (Sstate.WG[INDUPDS] >= 0)
#ifdef IMLI
                           + (WI[INDUPDS] >= 0)
#endif
                          )
#endif
        ;

    // Minimal benefit in trying to avoid accuracy loss on low confidence SC prediction and  high/medium confidence on
    // TAGE
    //  but just uses 2 counters 0.3 % MPKI reduction
    if (Pstate.pred_inter != SCPRED) {
      // Choser uses TAGE confidence and |LSUM|
      Pstate.pred_taken = SCPRED;
      tage_component = TAGE_SC;
      if (Pstate.HighConf) {
        // if |LSUM| is 'much' smaller than threshold, final prediction is pred_inter(tage or loop)
        if ((abs(Pstate.LSUM) < Pstate.THRES / 4)) {
          Pstate.pred_taken = Pstate.pred_inter;
          tage_component = tage_component_inter;
        }
        // if |LSUM| is 'slightly' smaller than threshold(THRES / 4 <= |LSUM| < THRES / 2), select pred_inter when
        // SecondH
        // >= 0
        else if ((abs(Pstate.LSUM) < Pstate.THRES / 2)) {
          Pstate.pred_taken = (SecondH < 0) ? SCPRED : Pstate.pred_inter;
          tage_component = (SecondH < 0) ? TAGE_SC : tage_component_inter;
          if (Pstate.pred_taken == SCPRED && stat_on)
            STAT_EVENT(op->proc_id, TAGESCL_SC_SMALLLSUM + 2);  // SC from HighConf
        }
      }
      // if |LSUM| is 'much' smaller than threshold and FirstH < 0), select pred_inter
      if (Pstate.MedConf) {
        if ((abs(Pstate.LSUM) < Pstate.THRES / 4)) {
          Pstate.pred_taken = (FirstH < 0) ? SCPRED : Pstate.pred_inter;
          tage_component = (FirstH < 0) ? TAGE_SC : tage_component_inter;
          if (Pstate.pred_taken == SCPRED && stat_on)
            STAT_EVENT(op->proc_id, TAGESCL_SC_SMALLLSUM + 1);  // SC from MedConf
        }
      }
      if (!Pstate.MedConf && !Pstate.HighConf && Pstate.pred_taken == SCPRED && stat_on) {
        STAT_EVENT(op->proc_id, TAGESCL_SC_SMALLLSUM);  // exclusive SC not MedConf or HighConf
      }
    } else if (Pstate.pred_inter == SCPRED) {
      if (stat_on)
        STAT_EVENT(op->proc_id, TAGESCL_SC_SMALLLSUM + 3);
    }
  }

  if (stat_on) {
    if (tage_component == TAGE_SC) {
      int bias_sum = 0;
      if (TAGESCL64KB_SC_BIAS) {
        bias_sum = (2 * Bias[INDBIAS(Pstate)] + 1) + (2 * BiasSK[INDBIASSK(Pstate)] + 1) +
                   (2 * BiasBank[INDBIASBANK(Pstate)] + 1);
#ifdef VARTHRES
        bias_sum = (1 + (WB[INDUPDS] >= 0)) * bias_sum;
#endif
      }
      int gehl_sum = Pstate.LSUM - bias_sum;

      bool tage_pred = Pstate.pred_inter;
      bool bias_wants_flip = TAGESCL64KB_SC_BIAS && ((bias_sum >= 0) != tage_pred);
      bool gehl_wants_flip = ((gehl_sum >= 0) != tage_pred);

      // 0: bias only, 1: gehl only, 2: both
      int flip_cause = (bias_wants_flip && gehl_wants_flip) ? 2 : gehl_wants_flip ? 1 : 0;
      bool mispred = (Pstate.pred_taken != op->oracle_info.dir);

      if (flip_cause == 2) {
        // smallest |sum| that still overrides (must match the SC chooser above)
        int need = 0;  // low confidence: SC always overrides
        if (Pstate.HighConf) {
          if (SecondH < 0)
            need = Pstate.THRES / 4;  // SC was more often right in the THRES/4..THRES/2 range
          else
            need = Pstate.THRES / 2;
        } else if (Pstate.MedConf) {
          if (FirstH >= 0)
            need = Pstate.THRES / 4;  // else SC was more often right below THRES/4: always overrides
        }

        bool bias_enough = abs(bias_sum) >= need;
        bool gehl_enough = abs(gehl_sum) >= need;

        // 0: bias enough, 1: gehl enough, 2: either, 3: needs both
        int both_kind = 3;
        if (bias_enough && gehl_enough)
          both_kind = 2;
        else if (gehl_enough)
          both_kind = 1;
        else if (bias_enough)
          both_kind = 0;

        STAT_EVENT(op->proc_id, TAGESCL_SC_OVR_BOTH_BIAS_ENOUGH_CORRECT + both_kind * 2 + mispred);
        if (is_h2p(PC))
          STAT_EVENT(op->proc_id, TAGESCL_SC_OVR_H2P_BOTH_BIAS_ENOUGH_CORRECT + both_kind * 2 + mispred);
      }

      STAT_EVENT(op->proc_id, TAGESCL_SC_OVR_BIAS_ONLY_CORRECT + flip_cause * 2 + mispred);
      if (is_h2p(PC))
        STAT_EVENT(op->proc_id, TAGESCL_SC_OVR_H2P_BIAS_ONLY_CORRECT + flip_cause * 2 + mispred);
    }
    STAT_EVENT(op->proc_id,
               TAGESCL_COMP_TAGE_BASE_CORRECT + (Pstate.pred_taken != op->oracle_info.dir) + tage_component * 2);

    if (TAGESCL64KB_ALT && tage_used_alt && (tage_component_alt == TAGE_SHORT || tage_component_alt == TAGE_LONG))
      STAT_EVENT(op->proc_id, TAGESCL_COMP_TAGE_SHORT_ALT_CORRECT + (Pstate.tage_pred != op->oracle_info.dir) +
                                  (tage_component_alt - TAGE_SHORT) * 2);

    if (Pstate.HitBank > 0) {
      if (gtable[Pstate.HitBank][Pstate.GI[Pstate.HitBank]].pc != PC)
        STAT_EVENT(op->proc_id, TAGESCL_ALIAS_COMP_TAGE_BASE_CORRECT + (Pstate.pred_taken != op->oracle_info.dir) +
                                    tage_component * 2);
      else
        STAT_EVENT(op->proc_id, TAGESCL_CLEAN_COMP_TAGE_BASE_CORRECT + (Pstate.pred_taken != op->oracle_info.dir) +
                                    tage_component * 2);
    }

    if (btb_pred_miss(op->btb_pred_info))
      STAT_EVENT(op->proc_id, TAGESCL_COMP_BTB_MISS_TAGE_BASE_CORRECT + (Pstate.pred_taken != op->oracle_info.dir) +
                                  tage_component * 2);
  }

  // pc_profile bookkeeping (op fields only; never read by the predictor or timing model)
  op->pcprof_tage_comp = (uns8)tage_component;
  op->pcprof_tage_used_alt = TAGESCL64KB_ALT && tage_used_alt;
  op->pcprof_tage_hitbank = (int16)Pstate.HitBank;

  *bp_confidence = 0;
  if (Pstate.HighConf)
    *bp_confidence += 3;
  if (Pstate.MedConf)
    *bp_confidence += 2;
  if (Pstate.LowConf)
    *bp_confidence += 1;
  assert(*bp_confidence < 4);

  if ((Pstate.pred_taken != op->oracle_info.dir) && stat_on) {  // collect only for misprediction
    STAT_EVENT(op->proc_id, TAGESCL_CONF_0_PER_BASE_RECOVER_AT_EXEC + *bp_confidence + tage_component * 4);
  }
  return Pstate.pred_taken;
}

int TAGE64K::GetBrtypeFromOptype(OpType opType) {
  int brtype = 0;

  switch (opType) {
    case OPTYPE_RET_UNCOND:
    case OPTYPE_JMP_INDIRECT_UNCOND:
    case OPTYPE_JMP_INDIRECT_COND:
    case OPTYPE_CALL_INDIRECT_UNCOND:
    case OPTYPE_CALL_INDIRECT_COND:
    case OPTYPE_RET_COND:
      brtype = 2;
      break;
    case OPTYPE_JMP_DIRECT_COND:
    case OPTYPE_CALL_DIRECT_COND:
    case OPTYPE_JMP_DIRECT_UNCOND:
    case OPTYPE_CALL_DIRECT_UNCOND:
      brtype = 0;
      break;
    default:
      exit(1);
  }
  switch (opType) {
    case OPTYPE_JMP_DIRECT_COND:
    case OPTYPE_CALL_DIRECT_COND:
    case OPTYPE_JMP_INDIRECT_COND:
    case OPTYPE_CALL_INDIRECT_COND:
    case OPTYPE_RET_COND:
      brtype += 1;
      break;
    default:
      break;
  }
  return brtype;
}

void TAGE64K::HistoryUpdate(UINT64 PC, OpType opType, bool taken, UINT64 target) {
  int brtype = GetBrtypeFromOptype(opType);

  if (TAGESCL64KB_SC) {
#ifdef IMLI
    if (brtype & 1) {
#ifdef IMLI
      IMHIST[IMLIcount] = (IMHIST[IMLIcount] << 1) + taken;
#endif
      if (target < PC) {
        // This branch corresponds to a loop
        if (!taken) {
          // exit of the "loop"
          IMLIcount = 0;
        }
        if (taken) {
          if (IMLIcount < ((1 << Im[0]) - 1))
            IMLIcount++;
        }
      }
    }
#endif
    if (brtype & 1) {
      L_shist[INDLOCAL] = (L_shist[INDLOCAL] << 1) + (taken);
      S_slhist[INDSLOCAL] = ((S_slhist[INDSLOCAL] << 1) + taken) ^ (PC & 15);
      T_slhist[INDTLOCAL] = (T_slhist[INDTLOCAL] << 1) + taken;
    }
    // END UPDATE  HISTORIES
  }
}

void TAGE64K::SpecUpdateAtCond(UINT64 PC, bool dir, bool off_path) {
  if (TAGESCL64KB_LOOP)
    SpecLoopUpdate(PC, dir, Pstate.on_path_phist, Pstate.on_path_ptghist, off_path);

  if (TAGESCL64KB_SC) {
    bool SCPRED = (Pstate.LSUM >= 0);
    if ((SCPRED != dir) || ((abs(Pstate.LSUM) < Pstate.THRES))) {
      // With no live checkpoint nothing can restore these writes
      std::deque<GehlUndo>* undo = checkpoints.empty() ? nullptr : &gehl_undo;
      Gupdate((PC << 1) + Pstate.pred_inter, dir, Sstate.GHIST, Gm.data(), Sstate.GGEHL.data(), GNB, LOGGNB,
              Sstate.WG.data(), Pstate.LSUM, undo);
      Gupdate(PC, dir, Sstate.phist, Pm.data(), Sstate.PGEHL.data(), PNB, LOGPNB, Sstate.WP.data(), Pstate.LSUM, undo);
    }
  }
}

void TAGE64K::SpecUpdate(UINT64 PC, OpType opType, bool dir, UINT64 target) {
  int brtype = GetBrtypeFromOptype(opType);
  GlobalStateUpdate(PC, target, brtype, dir);
  if (SPEC_LEVEL >= BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON)
    HistoryUpdate(PC, opType, dir, target);
}

void TAGE64K::GlobalStateUpdate(UINT64 PC, UINT64 br_target, int brtype, bool pred_dir) {
  if (TAGESCL64KB_SC) {
    if (brtype & 1)
      Sstate.GHIST = (Sstate.GHIST << 1) + (pred_dir & (br_target < PC));
  }

  int T = ((PC ^ (PC >> 2))) ^ pred_dir;
  int PATH = PC ^ (PC >> 2) ^ (PC >> 4);
  // if branch is indirect, encode global history with 3 bits. Otherwise, 2 bits
  // int maxt = ((brtype & 2) != 0) ? 3 : 2;
  int maxt = 2;
  if (brtype & 1)
    maxt = 2;
  else if ((brtype & 2))
    maxt = 3;

  if ((brtype == 3) & pred_dir) {
    T = (T ^ (br_target >> 2));
    PATH = PATH ^ (br_target >> 2) ^ (br_target >> 4);
  }

  for (int t = 0; t < maxt; t++) {
    bool DIR = (T & 1);
    T >>= 1;
    int PATHBIT = (PATH & 127);
    PATH >>= 1;
    // update  history
    Sstate.ptghist--;  // pointer of global history
    ASSERT(0, BitsSinceOldestCheckpoint() <= HISTBUFFERLENGTH - MAXHIST);
    Sstate.ghist[Sstate.ptghist & (HISTBUFFERLENGTH - 1)] = DIR;
    Sstate.phist = (Sstate.phist << 1) ^ PATHBIT;

    // Only the odd banks' folded histories are read (UpdateAddr derives each even bank from the odd one before it)
    // The three folded histories of a bank share OLENGTH, so they shift the same bits in and out
    for (int i = 1; i <= NHIST; i += 2) {
      unsigned out = Sstate.ghist[(Sstate.ptghist + Sstate.ch_i[i].OLENGTH) & (HISTBUFFERLENGTH - 1)];
      Sstate.ch_i[i].update(DIR, out);
      Sstate.ch_t[0][i].update(DIR, out);
      Sstate.ch_t[1][i].update(DIR, out);
    }
  }
  Sstate.phist = (Sstate.phist & ((1 << PHISTWIDTH) - 1));  // path history
}

// PREDICTOR UPDATE
void TAGE64K::NonSpecUpdateAtCond(UINT64 PC, OpType opType, bool resolveDir, bool predDir, UINT64 branchTarget,
                                  Counter branch_id) {
  if (SPEC_LEVEL < BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON)
    UpdatePredictor(PC, opType, resolveDir, predDir, branchTarget, Pstate);
  else {
    auto& key_index = predictor_states.get<0>();
    auto pit = key_index.find(branch_id);
    assert(pit != key_index.end());
    auto& mutable_state = const_cast<PredictorStates&>(pit->state);
    UpdatePredictor(PC, opType, resolveDir, predDir, branchTarget, mutable_state);
  }
}

// UpdatePredictor uses predictor state (pstate) from one of two sources:
// 1. For spec_level 0-3: Uses the global Pstate variable directly
// 2. For spec_level 4: Uses a snapshot from the predictor_states container
//    where each entry maintains a separate copy of predictor states
// This allows handling both on/off-path speculation while
// maintaining correct predictor state for each path.
void TAGE64K::UpdatePredictor(UINT64 PC, OpType opType, bool resolveDir, bool predDir, UINT64 branchTarget,
                              const PredictorStates& pstate) {
  if (TAGESCL64KB_LOOP) {
    if (pstate.LVALID) {
      if (pstate.pred_taken != pstate.predloop)
        ctrupdate(WITHLOOP, (pstate.predloop == resolveDir), 7);
    }
    if (SPEC_LEVEL < BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON)  // else on recovery, see RestoreStates
      LoopUpdate(resolveDir, (pstate.pred_taken != resolveDir), pstate);
  }

  if (TAGESCL64KB_SC) {
    bool SCPRED = (pstate.LSUM >= 0);
    if (pstate.pred_inter != SCPRED) {
      if ((abs(pstate.LSUM) < pstate.THRES))
        if ((pstate.HighConf)) {
          if ((abs(pstate.LSUM) < pstate.THRES / 2))
            if ((abs(pstate.LSUM) >= pstate.THRES / 4))
              ctrupdate(SecondH, (pstate.pred_inter == resolveDir), CONFWIDTH);
        }
      if ((pstate.MedConf))
        if ((abs(pstate.LSUM) < pstate.THRES / 4)) {
          ctrupdate(FirstH, (pstate.pred_inter == resolveDir), CONFWIDTH);
        }
    }

    if ((SCPRED != resolveDir) || ((abs(pstate.LSUM) < pstate.THRES))) {
      {
        if (SCPRED != resolveDir) {
          Pupdatethreshold[INDUPD] += 1;
          updatethreshold += 1;
        }

        else {
          Pupdatethreshold[INDUPD] -= 1;
          updatethreshold -= 1;
        }

        if (Pupdatethreshold[INDUPD] >= (1 << (WIDTHRESP - 1)))
          Pupdatethreshold[INDUPD] = (1 << (WIDTHRESP - 1)) - 1;
        // Pupdatethreshold[INDUPD] could be negative
        if (Pupdatethreshold[INDUPD] < -(1 << (WIDTHRESP - 1)))
          Pupdatethreshold[INDUPD] = -(1 << (WIDTHRESP - 1));
        if (updatethreshold >= (1 << (WIDTHRES - 1)))
          updatethreshold = (1 << (WIDTHRES - 1)) - 1;
        // updatethreshold could be negative
        if (updatethreshold < -(1 << (WIDTHRES - 1)))
          updatethreshold = -(1 << (WIDTHRES - 1));
      }
#ifdef VARTHRES
      if (TAGESCL64KB_SC_BIAS) {
        int XSUM =
            pstate.LSUM - ((WB[INDUPDS] >= 0) * ((2 * Bias[INDBIAS(pstate)] + 1) + (2 * BiasSK[INDBIASSK(pstate)] + 1) +
                                                 (2 * BiasBank[INDBIASBANK(pstate)] + 1)));
        if ((XSUM + ((2 * Bias[INDBIAS(pstate)] + 1) + (2 * BiasSK[INDBIASSK(pstate)] + 1) +
                     (2 * BiasBank[INDBIASBANK(pstate)] + 1)) >=
             0) != (XSUM >= 0))
          ctrupdate(WB[INDUPDS],
                    (((2 * Bias[INDBIAS(pstate)] + 1) + (2 * BiasSK[INDBIASSK(pstate)] + 1) +
                          (2 * BiasBank[INDBIASBANK(pstate)] + 1) >=
                      0) == resolveDir),
                    EWIDTH);
      }
#endif
    ctrupdate(Bias[INDBIAS(pstate)], resolveDir, PERCWIDTH);
    ctrupdate(BiasSK[INDBIASSK(pstate)], resolveDir, PERCWIDTH);
    ctrupdate(BiasBank[INDBIASBANK(pstate)], resolveDir, PERCWIDTH);
#ifdef LOCALH
    Gupdate(PC, resolveDir, pstate.L_hist, Lm.data(), LGEHL.data(), LNB, LOGLNB, WL.data(), pstate.LSUM);
#ifdef LOCALS
    Gupdate(PC, resolveDir, pstate.S_hist, Sm.data(), SGEHL.data(), SNB, LOGSNB, WS.data(), pstate.LSUM);
#endif
#ifdef LOCALT
    Gupdate(PC, resolveDir, pstate.T_hist, Tm.data(), TGEHL.data(), TNB, LOGTNB, WT.data(), pstate.LSUM);
#endif
#endif

#ifdef IMLI
    Gupdate(PC, resolveDir, pstate.IM_hist, IMm.data(), IMGEHL.data(), IMNB, LOGIMNB, WIM.data(), pstate.LSUM);
    Gupdate(PC, resolveDir, pstate.IMLI_cnt, Im.data(), IGEHL.data(), INB, LOGINB, WI.data(), pstate.LSUM);
#endif
    }
  }

  // TAGE UPDATE
  bool ALLOC = ((pstate.tage_pred != resolveDir) & (pstate.HitBank < NHIST));
  int hit_idx = pstate.HitBank;
  int alt_idx = pstate.AltBank;
  if (SPEC_LEVEL >= BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON) {
    hit_idx = noskip_index[pstate.HitBank];
    if (TAGESCL64KB_ALT)
      alt_idx = noskip_index[pstate.AltBank];
  }

  // do not allocate too often if the overall prediction is correct

  if (pstate.HitBank > 0) {
    // Manage the selection between longest matching and alternate matching
    // for "pseudo"-newly allocated longest matching entry
    // this is extremely important for TAGE only, not that important when the overall predictor is implemented
    bool PseudoNewAlloc = (abs(2 * gtable[pstate.HitBank][pstate.GI[hit_idx]].ctr + 1) <= 1);
    // an entry is considered as newly allocated if its prediction counter is weak
    if (PseudoNewAlloc) {
      if (pstate.LongestMatchPred == resolveDir)
        ALLOC = false;
      // if it was delivering the correct prediction, no need to allocate a new entry
      // even if the overall prediction was false
      if (TAGESCL64KB_ALT) {
        if (pstate.LongestMatchPred != pstate.alttaken) {
          ctrupdate(use_alt_on_na[INDUSEALT(pstate)], (pstate.alttaken == resolveDir), ALTWIDTH);
        }
      }
    }
  }

  if (pstate.pred_taken == resolveDir)
    if ((MYRANDOM(pstate.on_path_phist, pstate.on_path_ptghist, false) & 31) != 0)
      ALLOC = false;

  if (ALLOC) {
    int T = NNN;

    int A = 1;
    if ((MYRANDOM(pstate.on_path_phist, pstate.on_path_ptghist, false) & 127) < 32)
      A = 2;
    int Penalty = 0;
    int NA = 0;
    int DEP = ((((pstate.HitBank - 1 + 2 * A) & 0xffe)) ^
               (MYRANDOM(pstate.on_path_phist, pstate.on_path_ptghist, false) & 1));
    // just a complex formula to chose between X and X+1, when X is odd: sorry

    for (int I = DEP; I < NHIST; I += 2) {
      int i = I + 1;
      bool Done = false;
      if (NOSKIP[i]) {
        int idx = i;
        if (SPEC_LEVEL >= BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON)
          idx = noskip_index[i];
        if (gtable[i][pstate.GI[idx]].u == 0) {
#define OPTREMP
          // the replacement is optimized with a single u bit: 0.2 %
#ifdef OPTREMP
          if (abs(2 * gtable[i][pstate.GI[idx]].ctr + 1) <= 3)
#endif
          {
            L2WriteBack(i, pstate.GI[idx], pstate.GTAG[idx]);
            gtable[i][pstate.GI[idx]].tag = pstate.GTAG[idx];
            gtable[i][pstate.GI[idx]].pc = PC;
            gtable[i][pstate.GI[idx]].ctr = (resolveDir) ? 0 : -1;
            NA++;
            if (T <= 0) {
              break;
            }
            I += 2;
            Done = true;
            T -= 1;
          }
#ifdef OPTREMP
          else {
            if (gtable[i][pstate.GI[idx]].ctr > 0)
              gtable[i][pstate.GI[idx]].ctr--;
            else
              gtable[i][pstate.GI[idx]].ctr++;
          }

#endif

        }

        else {
          Penalty++;
        }
      }

      if (!Done) {
        i = (I ^ 1) + 1;
        if (NOSKIP[i]) {
          int idx = i;
          if (SPEC_LEVEL >= BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON)
            idx = noskip_index[i];

          if (gtable[i][pstate.GI[idx]].u == 0) {
#ifdef OPTREMP
            if (abs(2 * gtable[i][pstate.GI[idx]].ctr + 1) <= 3)
#endif

            {
              L2WriteBack(i, pstate.GI[idx], pstate.GTAG[idx]);
              gtable[i][pstate.GI[idx]].tag = pstate.GTAG[idx];
              gtable[i][pstate.GI[idx]].pc = PC;
              gtable[i][pstate.GI[idx]].ctr = (resolveDir) ? 0 : -1;
              NA++;
              if (T <= 0) {
                break;
              }
              I += 2;
              T -= 1;
            }
#ifdef OPTREMP
            else {
              if (gtable[i][pstate.GI[idx]].ctr > 0)
                gtable[i][pstate.GI[idx]].ctr--;
              else
                gtable[i][pstate.GI[idx]].ctr++;
            }

#endif

          } else {
            Penalty++;
          }
        }
      }
    }
    TICK += (Penalty - 2 * NA);

    // just the best formula for the Championship:
    // In practice when one out of two entries are useful
    if (TICK < 0)
      TICK = 0;
    if (TICK >= BORNTICK) {
      for (int i = 1; i <= BORN; i += BORN - 1)
        for (int j = 0; j < SizeTable[i]; j++)
          gtable[i][j].u >>= 1;
      TICK = 0;
    }
  }

  // update predictions
  if (pstate.HitBank > 0) {
    if (abs(2 * gtable[pstate.HitBank][pstate.GI[hit_idx]].ctr + 1) == 1)
      if (pstate.LongestMatchPred != resolveDir) {  // acts as a protection
        if (TAGESCL64KB_ALT) {
          if (alt_idx > 0) {
            ctrupdate(gtable[pstate.AltBank][pstate.GI[alt_idx]].ctr, resolveDir, CWIDTH);
          }
          if (alt_idx == 0)
            baseupdate(resolveDir, PC);
        } else
          baseupdate(resolveDir, PC);
      }
    ctrupdate(gtable[pstate.HitBank][pstate.GI[hit_idx]].ctr, resolveDir, CWIDTH);
    // sign changes: no way it can have been useful
    if (abs(2 * gtable[pstate.HitBank][pstate.GI[hit_idx]].ctr + 1) == 1)
      gtable[pstate.HitBank][pstate.GI[hit_idx]].u = 0;
    if (TAGESCL64KB_ALT) {
      if (pstate.alttaken == resolveDir)
        if (alt_idx > 0)
          if (abs(2 * gtable[pstate.AltBank][pstate.GI[alt_idx]].ctr + 1) == 7)
            if (gtable[pstate.HitBank][pstate.GI[hit_idx]].u == 1) {
              if (pstate.LongestMatchPred == resolveDir) {
                gtable[pstate.HitBank][pstate.GI[hit_idx]].u = 0;
              }
            }
    }
  }
  else
    baseupdate(resolveDir, PC);

  if (pstate.HitBank > 0) {
    if (TAGESCL64KB_ALT) {
      if (pstate.LongestMatchPred != pstate.alttaken)
        if (pstate.LongestMatchPred == resolveDir) {
          if (gtable[pstate.HitBank][pstate.GI[hit_idx]].u < (1 << UWIDTH) - 1)
            gtable[pstate.HitBank][pstate.GI[hit_idx]].u++;
        }
    } else if (pstate.LongestMatchPred == resolveDir) {
      if (gtable[pstate.HitBank][pstate.GI[hit_idx]].u < (1 << UWIDTH) - 1)
        gtable[pstate.HitBank][pstate.GI[hit_idx]].u++;
    }
  }

  // END TAGE UPDATE
  if (SPEC_LEVEL < BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON)  // else speculative, in SpecUpdate
    HistoryUpdate(PC, opType, resolveDir, branchTarget);
}

#define GINDEX                                                                                        \
  (((long long)PC) ^ bhist ^ (bhist >> (8 - i)) ^ (bhist >> (16 - 2 * i)) ^ (bhist >> (24 - 3 * i)) ^ \
   (bhist >> (32 - 3 * i)) ^ (bhist >> (40 - 4 * i))) &                                               \
      ((1 << (logs - (i >= (NBR - 2)))) - 1)
int TAGE64K::Gpredict(UINT64 PC, long long BHIST, int* length, int8_t** tab, int NBR, int logs, int8_t* W) {
  int PERCSUM = 0;
  for (int i = 0; i < NBR; i++) {
    long long bhist = BHIST & ((long long)((1 << length[i]) - 1));
    long long index = GINDEX;

    int8_t ctr = tab[i][index];

    PERCSUM += (2 * ctr + 1);
  }
#ifdef VARTHRES
  PERCSUM = (1 + (W[INDUPDS] >= 0)) * PERCSUM;
#endif
  return ((PERCSUM));
}
void TAGE64K::Gupdate(UINT64 PC, bool taken, long long BHIST, int* length, int8_t** tab, int NBR, int logs, int8_t* W,
                      int LSUM, std::deque<GehlUndo>* undo) {
  int PERCSUM = 0;

  for (int i = 0; i < NBR; i++) {
    long long bhist = BHIST & ((long long)((1 << length[i]) - 1));
    long long index = GINDEX;

    PERCSUM += (2 * tab[i][index] + 1);
    if (undo)
      undo->push_back({&tab[i][index], tab[i][index]});
    ctrupdate(tab[i][index], taken, PERCWIDTH);
  }
#ifdef VARTHRES
  {
    int XSUM = LSUM - ((W[INDUPDS] >= 0)) * PERCSUM;
    if ((XSUM + PERCSUM >= 0) != (XSUM >= 0))
      ctrupdate(W[INDUPDS], ((PERCSUM >= 0) == taken), EWIDTH);
  }
#endif
}

void TAGE64K::TrackOtherInst(UINT64 PC, OpType opType, bool taken, UINT64 branchTarget) {
  if (SPEC_LEVEL < BP_PRED_ONOFF_SPEC_UPDATE_S_ONOFF_UPDATE_N_ON)  // else speculative, in SpecUpdate
    HistoryUpdate(PC, opType, taken, branchTarget);
}

int TAGE64K::lindex(UINT64 PC) {
  return (((PC ^ (PC >> 2)) & ((1 << (LOGL - 2)) - 1)) << 2);
}

// loop prediction: only used if high confidence
// skewed associative 4-way
// At fetch time: speculative
#define CONFLOOP 15
bool TAGE64K::getloop(UINT64 PC) {
  Pstate.LHIT = -1;

  int LI = Pstate.LI = lindex(PC);
  int LIB = Pstate.LIB = ((PC >> (LOGL - 2)) & ((1 << (LOGL - 2)) - 1));
  int LTAG = (PC >> (LOGL - 2)) & ((1 << 2 * LOOPTAG) - 1);
  LTAG ^= (LTAG >> LOOPTAG);
  LTAG = Pstate.LTAG = (LTAG & ((1 << LOOPTAG) - 1));

  for (int i = 0; i < 4; i++) {
    int index = (LI ^ ((LIB >> i) << 2)) + i;

    if (Sstate.ltable[index].TAG == LTAG) {
      Pstate.LHIT = i;
      Pstate.LVALID = ((Sstate.ltable[index].confid == CONFLOOP) ||
                       (Sstate.ltable[index].confid * Sstate.ltable[index].NbIter > 128));

      if (Sstate.ltable[index].CurrentIter + 1 == Sstate.ltable[index].NbIter)
        return (!(Sstate.ltable[index].dir));
      return ((Sstate.ltable[index].dir));
    }
  }

  Pstate.LVALID = false;
  return (false);
}

void TAGE64K::SpecLoopUpdate(UINT64 PC, bool Taken, long long on_path_phist, int on_path_ptghist, bool off_path) {
  if (Pstate.LHIT < 0)
    return;
  // Calculate index into loop predictor table
  int index = (Pstate.LI ^ ((Pstate.LIB >> Pstate.LHIT) << 2)) + Pstate.LHIT;
  auto& entry = Sstate.ltable[index];

  // Handle valid loop prediction
  if (Pstate.LVALID) {
    if (Taken != Pstate.predloop) {
      // Free the entry on misprediction
      entry.NbIter = 0;
      entry.age = 0;
      entry.confid = 0;
      entry.CurrentIter = 0;
      return;
    }
    // Increment age when prediction differs from TAGE or randomly
    if ((Pstate.predloop != Pstate.tage_pred) || ((MYRANDOM(on_path_phist, on_path_ptghist, off_path) & 7) == 0))
      if (entry.age < CONFLOOP)
        entry.age++;
  }

  // Update iteration counter
  entry.CurrentIter++;
  entry.CurrentIter &= ((1 << WIDTHNBITERLOOP) - 1);

  // Reset on overflow
  if (entry.CurrentIter > entry.NbIter) {
    entry.confid = 0;
    entry.NbIter = 0;
  }

  // Handle direction change
  if (Taken != entry.dir) {
    if (entry.CurrentIter == entry.NbIter) {
      // Increment confidence if not saturated
      if (entry.confid < CONFLOOP)
        entry.confid++;
      // Free entry for small loops (1-2 iterations)
      if (entry.NbIter < 3) {
        entry.dir = Taken;
        entry.NbIter = 0;
        entry.age = 0;
        entry.confid = 0;
      }
    } else {
      // Handle first complete iteration or mismatch
      if (entry.NbIter == 0) {
        entry.confid = 0;
        entry.NbIter = entry.CurrentIter;
      } else {
        // Free entry on iteration count mismatch
        entry.NbIter = 0;
        entry.confid = 0;
      }
    }
    entry.CurrentIter = 0;
  }
}

void TAGE64K::LoopUpdate(bool Taken, bool ALLOC, const PredictorStates& pstate) {
  if (pstate.LHIT >= 0) {
    return;
  }

  if (!ALLOC)
    return;

  UINT64 X = MYRANDOM(pstate.on_path_phist, pstate.on_path_ptghist, false) & 3;
  // 25% chance to attempt allocation
  if ((MYRANDOM(pstate.on_path_phist, pstate.on_path_ptghist, false) & 3) != 0)
    return;
  for (int i = 0; i < 4; i++) {
    int LHIT = (X + i) & 3;
    int index = (pstate.LI ^ ((pstate.LIB >> LHIT) << 2)) + LHIT;
    if (Sstate.ltable[index].age == 0) {
      Sstate.ltable[index].dir = !Taken;
      // most of mispredictions are on last iterations
      Sstate.ltable[index].TAG = pstate.LTAG;
      Sstate.ltable[index].NbIter = 0;
      Sstate.ltable[index].age = 7;
      Sstate.ltable[index].confid = 0;
      Sstate.ltable[index].CurrentIter = 0;
      break;
    } else
      Sstate.ltable[index].age--;
    break;
  }
}

void TAGE64K::ComparePredictor(const PredictorStates& state) {
  if (TAGESCL64KB_SC) {
    ASSERTM(0, Pstate.LSUM == state.LSUM, "id: %llu LSUM mismatch: %d vs %d", branch_id, Pstate.LSUM, state.LSUM);
    ASSERTM(0, Pstate.THRES == state.THRES, "id: %llu THRES mismatch: %d vs %d", branch_id, Pstate.THRES, state.THRES);
  }
  if (TAGESCL64KB_LOOP) {
    ASSERTM(0, Pstate.predloop == state.predloop, "id: %llu predloop mismatch", branch_id);
    ASSERTM(0, Pstate.LHIT == state.LHIT, "id: %llu LHIT mismatch: %d vs %d", branch_id, Pstate.LHIT, state.LHIT);
    ASSERTM(0, Pstate.LVALID == state.LVALID, "id: %llu LVALID mismatch", branch_id);
  }
  ASSERTM(0, Pstate.pred_taken == state.pred_taken, "id: %llu pred_taken mismatch", branch_id);
  ASSERTM(0, Pstate.tage_pred == state.tage_pred, "tage_pred mismatch");
  ASSERTM(0, Pstate.pred_inter == state.pred_inter, "pred_inter mismatch");
  ASSERTM(0, Pstate.LongestMatchPred == state.LongestMatchPred, "LongestMatchPred mismatch");
  ASSERTM(0, Pstate.HighConf == state.HighConf, "HighConf mismatch");
  ASSERTM(0, Pstate.MedConf == state.MedConf, "MedConf mismatch");
  ASSERTM(0, Pstate.LowConf == state.LowConf, "LowConf mismatch");
  ASSERTM(0, Pstate.HitBank == state.HitBank, "id: %llu HitBank mismatch: %d vs %d", branch_id, Pstate.HitBank,
          state.HitBank);
  if (TAGESCL64KB_ALT) {
    ASSERTM(0, Pstate.alttaken == state.alttaken, "alttaken mismatch");
    ASSERTM(0, Pstate.AltConf == state.AltConf, "AltConf mismatch");
    ASSERTM(0, Pstate.AltBank == state.AltBank, "id: %llu AltBank mismatch: %d vs %d", branch_id, Pstate.AltBank,
            state.AltBank);
  }
  // Example how to print all states
  // ASSERTM(0, Pstate.HitBank == state.HitBank,
  //         "id: %llu HitBank mismatch: %d vs %d\n"
  //         "Pstate: %s\n"
  //         "_Pstate: %s\n"
  //         "Sstate: %s\n"
  //         "_Sstate: %s",
  //         branch_id, Pstate.HitBank, state.HitBank,
  //         Pstate.to_string().c_str(),
  //         state.to_string().c_str(),
  //         Sstate.to_string().c_str(),
  //         state.to_string().c_str());

  // Compare GI and GTAG arrays
  int j = 0;
  for (int i = 0; i <= NHIST; i++) {
    if (NOSKIP[i]) {
      ASSERTM(0, Pstate.GI[i] == state.GI[j], "GI[%d] mismatch: %d vs %d", i, Pstate.GI[i], state.GI[j]);
      ASSERTM(0, Pstate.GTAG[i] == state.GTAG[j], "GTAG[%d] mismatch: %u vs %u", i, Pstate.GTAG[i], state.GTAG[j]);
      j++;
    }
  }
}

void TAGE64K::CompareCheckpoint(const Checkpoint& state) {
  ASSERTM(0, Sstate.ptghist == state.ptghist, "ptghist mismatch: %d vs %d", Sstate.ptghist, state.ptghist);
  ASSERTM(0, Sstate.phist == state.phist, "phist mismatch: %lld vs %lld", Sstate.phist, state.phist);

  // Compare folded histories
  for (int i = 0; i <= NHIST; i++) {
    ASSERTM(0, Sstate.ch_i[i].comp == state.ch_i[i].comp, "ch_i[%d].comp mismatch: %u vs %u", i, Sstate.ch_i[i].comp,
            state.ch_i[i].comp);
    ASSERTM(0, Sstate.ch_i[i].CLENGTH == state.ch_i[i].CLENGTH, "ch_i[%d].CLENGTH mismatch: %d vs %d", i,
            Sstate.ch_i[i].CLENGTH, state.ch_i[i].CLENGTH);
    ASSERTM(0, Sstate.ch_i[i].OLENGTH == state.ch_i[i].OLENGTH, "ch_i[%d].OLENGTH mismatch: %d vs %d", i,
            Sstate.ch_i[i].OLENGTH, state.ch_i[i].OLENGTH);
    ASSERTM(0, Sstate.ch_i[i].OUTPOINT == state.ch_i[i].OUTPOINT, "ch_i[%d].OUTPOINT mismatch: %d vs %d", i,
            Sstate.ch_i[i].OUTPOINT, state.ch_i[i].OUTPOINT);

    for (int j = 0; j < 2; j++) {
      ASSERTM(0, Sstate.ch_t[j][i].comp == state.ch_t[j][i].comp, "ch_t[%d][%d].comp mismatch: %u vs %u", j, i,
              Sstate.ch_t[j][i].comp, state.ch_t[j][i].comp);
      ASSERTM(0, Sstate.ch_t[j][i].CLENGTH == state.ch_t[j][i].CLENGTH, "ch_t[%d][%d].CLENGTH mismatch: %d vs %d", j, i,
              Sstate.ch_t[j][i].CLENGTH, state.ch_t[j][i].CLENGTH);
      ASSERTM(0, Sstate.ch_t[j][i].OLENGTH == state.ch_t[j][i].OLENGTH, "ch_t[%d][%d].OLENGTH mismatch: %d vs %d", j, i,
              Sstate.ch_t[j][i].OLENGTH, state.ch_t[j][i].OLENGTH);
      ASSERTM(0, Sstate.ch_t[j][i].OUTPOINT == state.ch_t[j][i].OUTPOINT, "ch_t[%d][%d].OUTPOINT mismatch: %d vs %d", j,
              i, Sstate.ch_t[j][i].OUTPOINT, state.ch_t[j][i].OUTPOINT);
    }
  }

  if (TAGESCL64KB_SC) {
    ASSERTM(0, Sstate.GHIST == state.GHIST, "GHIST mismatch: %lld vs %lld", Sstate.GHIST, state.GHIST);
    // GGEHL/PGEHL: each counter written since the checkpoint holds its value from the first write after it
    std::set<int8_t*> seen;
    for (auto e = gehl_undo.begin() + (state.gehl_undo_pos - gehl_undo_base); e != gehl_undo.end(); ++e)
      if (seen.insert(e->ctr).second)
        ASSERTM(0, *e->ctr == e->old, "GEHL counter mismatch: %d vs %d", *e->ctr, e->old);

    // Compare weight tables
    for (int i = 0; i < (1 << LOGSIZEUPS); i++) {
      ASSERTM(0, Sstate.WG[i] == state.WG[i], "WG[%d] mismatch: %d vs %d", i, Sstate.WG[i], state.WG[i]);
      ASSERTM(0, Sstate.WP[i] == state.WP[i], "WP[%d] mismatch: %d vs %d", i, Sstate.WP[i], state.WP[i]);
    }
  }
}
