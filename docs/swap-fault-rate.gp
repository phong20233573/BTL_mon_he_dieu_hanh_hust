# Run from the repository root with: gnuplot docs/swap-fault-rate.gp
set terminal svg size 780,460 font "sans-serif,13"
set output "docs/swap-fault-rate.svg"
set datafile separator ","
set title "Page replacement on 128 MiB of RAM" font ",20" offset 0,0.2
set ylabel "Swap-in faults per page reference (%)"
set xlabel "256 MiB workload (bars: mean, whiskers: min-max)"
set xtics ("Sequential scan" 0, "Hot/cold locality" 1)
set xrange [-0.55:1.55]
set yrange [0:110]
set ytics 0,20,100
set format y "%g%%"
set grid ytics back lc rgb "#dbe3ec"
set border 3 lc rgb "#475569"
set tics nomirror
set key top right horizontal
set style fill solid 0.95 noborder

csv = "docs/swap-summary.csv"
stats csv using (stringcolumn(1) eq "lru" ? 1 : 0) nooutput
has_lru = STATS_max > 0
policies = has_lru ? "fifo clock lru" : "fifo clock"
labels = "FIFO Clock LRU"
colors = "#2159a0 #ad3b18 #186e55"
error_colors = "#163b6a #742a17 #104a39"
series = words(policies)
spacing = has_lru ? 0.27 : 0.34
set boxwidth (has_lru ? 0.23 : 0.29) absolute

x(workload) = workload eq "scan" ? 0 : 1
position(i) = stringcolumn(1) eq word(policies, i) ? \
              x(stringcolumn(2)) + spacing * (i - (series + 1) / 2.0) : 1/0

plot for [i=1:series] csv using (position(i)):4 with boxes lc rgb word(colors, i) title word(labels, i), \
     for [i=1:series] csv using (position(i)):4:6:7 with yerrorbars lc rgb word(error_colors, i) notitle, \
     for [i=1:series] csv using (position(i)):($4 - 4):(sprintf("%.2f%%", $4)) with labels tc rgb "white" notitle
