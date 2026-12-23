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
   "paper_period_2017_2018": -1.3,
   "design": -1.9,
   "holdout": -1.93
  },
  "perp_short_funding_15bps": {
   "paper_period_2017_2018": -1.7,
   "design": -1.47,
   "holdout": -1.93
  },
  "no_costs": {
   "paper_period_2017_2018": -0.57,
   "design": -0.74,
   "holdout": -0.09
  },
  "long_only_15bps": {
   "paper_period_2017_2018": -1.7,
   "design": -0.25,
   "holdout": -0.83
  }
 },
 "price_baseline": {
  "any_short_15bps": {
   "paper_period_2017_2018": -1.85,
   "design": -1.29,
   "holdout": -0.94
  },
  "perp_short_funding_15bps": {
   "paper_period_2017_2018": -2.03,
   "design": -0.96,
   "holdout": -0.98
  },
  "no_costs": {
   "paper_period_2017_2018": -1.15,
   "design": -0.35,
   "holdout": 0.16
  },
  "long_only_15bps": {
   "paper_period_2017_2018": -2.03,
   "design": -0.14,
   "holdout": -0.56
  }
 }
}

ASVI (Wikipedia): No edge, IC t 0.8/0.2, L/S Sharpe 0.45/0.14; direction chosen on design: as built -> No edge (0.45/0.14)
2020: trained on 9,291 samples, predicted 9,363, 32 s
2021: trained on 18,684 samples, predicted 8,317, 74 s
2022: trained on 26,992 samples, predicted 8,774, 134 s
2023: trained on 35,730 samples, predicted 8,091, 214 s
2024: trained on 43,862 samples, predicted 8,586, 311 s
2025: trained on 52,391 samples, predicted 8,824, 428 s
2026: trained on 61,233 samples, predicted 7,568, 564 s
gated          Edge (long/short)        IC t  14.9/7.5   L/S Sharpe  1.32/1.27  long-only h -0.15  corr min_effect 0.41350210312975416
gated_over_sd  Edge (long/short)        IC t  14.9/7.6   L/S Sharpe  1.31/1.26  long-only h -0.22  corr min_effect 0.41014206942317133
path_only      Edge (long/short)        IC t  14.7/6.3   L/S Sharpe  1.20/1.08  long-only h -0.26  corr min_effect 0.29331721296025254
ridge          Predicts, costs eat it   IC t  13.2/7.9   L/S Sharpe  0.81/0.89  long-only h  0.06  corr min_effect 0.5114362868543881
571 s
```
