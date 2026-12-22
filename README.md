# rdstore

Rモデルの世代をローカルディレクトリで管理する試作パッケージ。R 4.5以降、Zstandard対応のR、BLAKE3対応のdigest、Cコンパイラ、ハードリンク対応のファイルシステムを使う。ソースの親ディレクトリで `R CMD INSTALL rdstore` を実行する。

```r
library(rdstore)
fit <- lm(mpg ~ wt + cyl, data = mtcars)
store <- tempfile()
views <- list(beta = coef, covariance = vcov)
rd_save(fit, store, "first", views)
rd_read(store, "first", "beta")
rd_info(store, "first")
restored <- rd_read(store, "first")
stopifnot(identical(fit, restored))
```

## 保存単位

全体はRのXDR形式バージョン3で逐次シリアライズする。C側で32 KiB以上の大きな書き込みが連続する区間を最大1 MiB、他を最大32 KiBに分ける。各ブロックの圧縮前のBLAKE3をキーに、未保存分だけZstandardで圧縮して blocks/ に置く。最後に snapshots/ に世代別の索引を公開する。同じIDは上書きできない。

viewsにはモデルを書き換えない関数を指定する。保存時に結果を独立して保存するので、後から未指定の項目を取り出すには全体を読む。大きな結果を指定すると容量や保存時のメモリが増える。全体とビューの間で環境の同一性は保証しない。全体復元は通常のRDSと同じく、外部ポインタや実行中の接続の再利用は保証しない。

## 実測例

Apple Silicon、R 4.6.0。inst/compare.R の単発測定。mtcarsのlmに乱数の倍精度行列（2,097,152要素）を追加。初回はRDS zstdが16,082,701 B、書込46 ms、全体読込29 ms。rdstoreは16,107,872 B、79 ms、78 ms。係数ビューは圧縮後125 Bに加えて索引を読む。読込は計時表示で0.000秒。行列の1要素を置換した次世代は追加1,008,212 B、35 ms。ファイル長の合計であり、物理書込量ではない。キャッシュを制御していない。

## 運用上の制約

信頼できるローカルデータだけに使う。読み込み時に各ブロックを検証する。保存時は既存ブロックを再検証しない。世代間で共有するため、個別のブロックを手動削除しない。中断時の孤立ブロック回収や電源断後の復旧機能は未実装。研究データの唯一の保存先には使わない。差分保存でも毎回全体を走査する。挿入や広範囲の再推定では再利用率が下がりうる。

インストール後、ソースのルートで `Rscript --vanilla tests/roundtrip.R` を実行すると往復、世代保持、部分読込、共有・循環参照、欠損ブロックの検出を確認できる。
