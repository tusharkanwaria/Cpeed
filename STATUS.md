# Sidelined research, 2026-12-23

```
Fear & Greed 24-week EMA vs forward BTC log return (paper: negative):
  1w_paper_sample_to_2025_04       weeks  355  rank corr +0.02  slope/sd +0.005  NW t +0.84
  1w_after_paper                   weeks   83  rank corr -0.10  slope/sd -0.003  NW t -0.60
  1w_all                           weeks  438  rank corr +0.02  slope/sd +0.004  NW t +0.87
  4w_paper_sample_to_2025_04       weeks  355  rank corr +0.05  slope/sd +0.018  NW t +0.94
  4w_after_paper                   weeks   80  rank corr -0.21  slope/sd -0.020  NW t -0.90
  4w_all                           weeks  435  rank corr +0.03  slope/sd +0.015  NW t +0.92
  13w_paper_sample_to_2025_04      weeks  355  rank corr +0.07  slope/sd +0.026  NW t +0.43
  13w_after_paper                  weeks   71  rank corr -0.34  slope/sd -0.060  NW t -1.30
  13w_all                          weeks  426  rank corr +0.05  slope/sd +0.023  NW t +0.45
  26w_paper_sample_to_2025_04      weeks  355  rank corr -0.03  slope/sd -0.008  NW t -0.11
  26w_after_paper                  weeks   58  rank corr -0.72  slope/sd -0.155  NW t -5.61
  26w_all                          weeks  413  rank corr -0.03  slope/sd -0.015  NW t -0.23
  52w_paper_sample_to_2025_04      weeks  355  rank corr -0.24  slope/sd -0.178  NW t -1.94
  52w_after_paper                  weeks   32  rank corr -0.48  slope/sd -0.057  NW t -2.34
  52w_all                          weeks  387  rank corr -0.29  slope/sd -0.205  NW t -2.12

ElBahrawy et al. Wikipedia rule (Sharpe): {
 "wikipedia_rule": {
  "any_short_15bps": {
   "paper_period_2017_2018": -1.27,
   "design": -1.81,
   "holdout": -2.05
  },
  "perp_short_funding_15bps": {
   "paper_period_2017_2018": -1.62,
   "design": -1.39,
   "holdout": -2.04
  },
  "no_costs": {
   "paper_period_2017_2018": -0.55,
   "design": -0.73,
   "holdout": -0.23
  },
  "long_only_15bps": {
   "paper_period_2017_2018": -1.62,
   "design": -0.24,
   "holdout": -0.94
  }
 },
 "price_baseline": {
  "any_short_15bps": {
   "paper_period_2017_2018": -1.79,
   "design": -1.31,
   "holdout": -0.92
  },
  "perp_short_funding_15bps": {
   "paper_period_2017_2018": -1.9,
   "design": -0.94,
   "holdout": -0.95
  },
  "no_costs": {
   "paper_period_2017_2018": -1.06,
   "design": -0.39,
   "holdout": 0.17
  },
  "long_only_15bps": {
   "paper_period_2017_2018": -1.9,
   "design": -0.14,
   "holdout": -0.6
  }
 }
}

ASVI (Wikipedia): No edge, IC t 1.1/-1.1, L/S Sharpe -0.02/-0.75; direction chosen on design: as built -> No edge (-0.02/-0.75)
aanv30 top30: 12 coins/day, design L/S 0.45, hold-out -1.25, IC t 2.1/-1.1, No edge
aanv30 top50: 17 coins/day, design L/S 0.43, hold-out 0.32, IC t 3.0/-0.1, No edge
NADDU_active_addresses_as_written        design -0.11 hold-out  0.49 (BTC 0.18) in market 54%  No edge
NADDU_active_addresses_reversed          design  0.56 hold-out -0.55 (BTC 0.18) in market 41%  No edge
TRFEE_fees_btc_as_written                design  0.57 hold-out -0.60 (BTC 0.18) in market 64%  No edge
TRFEE_fees_btc_reversed                  design  0.16 hold-out  0.60 (BTC 0.18) in market 33%  No edge
TRFUS_fees_usd_as_written                design  0.68 hold-out -0.15 (BTC 0.18) in market 65%  No edge
TRFUS_fees_usd_reversed                  design  0.02 hold-out  0.41 (BTC 0.18) in market 33%  No edge
HRATE_hash_rate_as_written               design  0.28 hold-out  0.70 (BTC 0.18) in market 32%  No edge
HRATE_hash_rate_reversed                 design  1.18 hold-out -0.59 (BTC 0.18) in market 57%  No edge
NTRAN_transactions_as_written            design  0.97 hold-out -0.93 (BTC 0.18) in market 45%  No edge
NTRAN_transactions_reversed              design  0.26 hold-out  0.80 (BTC 0.18) in market 54%  No edge
== left_tail
== mom_crash
== portfolio_selection
olmar {'design_sharpe': -1.294, 'holdout_sharpe': -1.17, 'design_ann': -2.208, 'holdout_ann': -2.415, 'turnover_per_year': 400.871, 'verdict': 'No edge', 'no_cost': {'design_sharpe': -0.9395940210898035, 'holdout_sharpe': -0.8780564118441202, 'design_ann': -1.602050098539771, 'holdout_ann': -1.813446550015618}}
pamr {'design_sharpe': -1.135, 'holdout_sharpe': -1.6, 'design_ann': -1.671, 'holdout_ann': -2.977, 'turnover_per_year': 468.722, 'verdict': 'No edge', 'no_cost': {'design_sharpe': -0.6727997313397853, 'holdout_sharpe': -1.2126706989823768, 'design_ann': -0.990232800163327, 'holdout_ann': -2.255296539588158}}
== weekday
== halloween
== pca_statarb
base {"design": {"sharpe": 1.27, "ann": 0.415, "worst_21d": -0.231, "worst_single_short_day": -0.055, "avg_largest_short": 0.07}, "holdout": {"sharpe": 1.649, "ann": 0.488, "worst_21d": -0.174, "worst_single_short_day": -0.088, "avg_largest_short": 0.073}}
inv_vol {"design": {"sharpe": 1.196, "ann": 0.338, "worst_21d": -0.226, "worst_single_short_day": -0.055, "avg_largest_short": 0.069}, "holdout": {"sharpe": 1.278, "ann": 0.344, "worst_21d": -0.177, "worst_single_short_day": -0.03, "avg_largest_short": 0.074}}
cap_short {"design": {"sharpe": 1.215, "ann": 0.37, "worst_21d": -0.226, "worst_single_short_day": -0.038, "avg_largest_short": 0.043}, "holdout": {"sharpe": 1.444, "ann": 0.385, "worst_21d": -0.156, "worst_single_short_day": -0.067, "avg_largest_short": 0.05}}
inv_vol_cap {"design": {"sharpe": 1.224, "ann": 0.35, "worst_21d": -0.224, "worst_single_short_day": -0.037, "avg_largest_short": 0.042}, "holdout": {"sharpe": 1.337, "ann": 0.326, "worst_21d": -0.152, "worst_single_short_day": -0.032, "avg_largest_short": 0.05}}
chosen on the design period: base
2020: trained on 9,291 samples, predicted 9,363, 17 s
2021: trained on 18,684 samples, predicted 8,317, 40 s
2022: trained on 26,992 samples, predicted 8,774, 73 s
2023: trained on 35,730 samples, predicted 8,091, 118 s
2024: trained on 43,862 samples, predicted 8,586, 173 s
2025: trained on 52,391 samples, predicted 8,824, 238 s
2026: trained on 61,233 samples, predicted 7,568, 313 s
gated          Edge (long/short)        IC t  15.2/7.5   L/S Sharpe  1.31/1.30  long-only h -0.06  corr min_effect 0.39646066456526313
gated_over_sd  Edge (long/short)        IC t  15.2/7.5   L/S Sharpe  1.28/1.24  long-only h -0.23  corr min_effect 0.3967596646647328
path_only      Predicts, costs eat it   IC t  14.7/6.1   L/S Sharpe  1.23/0.99  long-only h -0.29  corr min_effect 0.27912912187393607
ridge          Predicts, costs eat it   IC t  13.2/7.9   L/S Sharpe  0.81/0.89  long-only h  0.06  corr min_effect 0.5114362868543881
317 s
```
