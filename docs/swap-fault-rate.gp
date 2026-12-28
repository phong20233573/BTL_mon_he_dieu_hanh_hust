# Run from the repository root with: gnuplot docs/swap-fault-rate.gp
set terminal svg size 1120,540 font "sans-serif,14" background rgb "white"
set output "docs/swap-fault-rate.svg"
set datafile separator ","
csv = "docs/swap-summary.csv"
set datafile columnheaders
stats csv using (strcol(2) eq "locality" ? $6 : 1/0):(strcol(2) eq "locality" ? $7 : 1/0) nooutput
spread = STATS_max_y - STATS_min_x
padding = spread > 0 ? spread * 0.23 : 0.01

array policies[3] = ["fifo", "clock", "lru"]
array names[3] = ["FIFO", "Clock", "LRU"]
array colors[3] = ["#2259a1", "#b74618", "#147460"]
group(i) = (strcol(1) eq policies[i] ? (strcol(2) eq "scan" ? 0 : 1) + (i-2)*0.27 : 1/0)
detail(i) = (strcol(1) eq policies[i] && strcol(2) eq "locality" ? i : 1/0)

set multiplot
set label 1 "Swap-in faults per page reference" at screen 0.05,0.925 font ",24" tc rgb "#152942"
set label 2 "xv6  /  128 MiB RAM  /  256 MiB workload" at screen 0.05,0.855 tc rgb "#41546a"
set label 3 "Values show mean fault rates. Whiskers show the minimum and maximum. Lower is better." at screen 0.05,0.055 tc rgb "#41546a"
set tmargin at screen 0.73
set bmargin at screen 0.18
set lmargin at screen 0.075
set rmargin at screen 0.54
set grid ytics back lc rgb "#dbe3ec"
set border 1 lc rgb "#475569"
set tics nomirror scale 0 textcolor rgb "#34485c"
set xtics offset 0,-0.5 ("Sequential scan" 0, "Hot/cold locality" 1)
set xrange [-0.52:1.52]
set yrange [0:108]
set ytics 0,20,100
set format y "%g%%"
set key at screen 0.305,0.80 center center horizontal samplen 1.5
set boxwidth 0.24 absolute
set style fill solid 1 noborder
plot for [i=1:3] csv using (group(i)):4 with boxes lc rgb colors[i] title names[i], \
     for [i=1:3] csv using (group(i)):4:6:7 with yerrorbars pt 0 lc rgb colors[i] notitle, \
     for [i=1:3] csv using (group(i)):($4-6):(sprintf("%.2f%%", $4)) with labels tc rgb "white" font ",12" notitle

unset label
unset key
set title "Hot/cold locality (zoom)" font ",17" tc rgb "#152942" offset 0,1
set lmargin at screen 0.65
set rmargin at screen 0.97
set xtics ("FIFO" 1, "Clock" 2, "LRU" 3)
set xrange [0.5:3.5]
set yrange [STATS_min_x-padding:STATS_max_y+padding]
set ytics autofreq
set format y "%.2f%%"
plot for [i=1:3] csv using (detail(i)):4:6:7 with yerrorbars pt 7 ps 1.7 lw 2 lc rgb colors[i], \
     for [i=1:3] csv using (detail(i)):7:(sprintf("%.4f%%", $4)) with labels offset 0,1.2 tc rgb colors[i] font ",15"
unset multiplot
unset output
