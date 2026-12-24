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
set boxwidth 0.22 absolute
set style fill solid 0.95 noborder

csv = "docs/swap-summary.csv"
x(workload) = workload eq "scan" ? 0 : 1
fifo(dummy) = stringcolumn(1) eq "fifo" ? x(stringcolumn(2)) - 0.24 : 1/0
clock(dummy) = stringcolumn(1) eq "clock" ? x(stringcolumn(2)) : 1/0
lru(dummy) = stringcolumn(1) eq "lru" ? x(stringcolumn(2)) + 0.24 : 1/0

plot csv using (fifo(0)):4 with boxes lc rgb "#2159a0" title "FIFO", \
     csv using (clock(0)):4 with boxes lc rgb "#ad3b18" title "Clock", \
     csv using (lru(0)):4 with boxes lc rgb "#287a58" title "LRU", \
     csv using (fifo(0)):4:6:7 with yerrorbars lc rgb "#163b6a" notitle, \
     csv using (clock(0)):4:6:7 with yerrorbars lc rgb "#742a17" notitle, \
     csv using (lru(0)):4:6:7 with yerrorbars lc rgb "#1c563e" notitle, \
     csv using (fifo(0)):($4 - 4):(sprintf("%.2f%%", $4)) with labels tc rgb "white" notitle, \
     csv using (clock(0)):($4 - 4):(sprintf("%.2f%%", $4)) with labels tc rgb "white" notitle, \
     csv using (lru(0)):($4 - 4):(sprintf("%.2f%%", $4)) with labels tc rgb "white" notitle
