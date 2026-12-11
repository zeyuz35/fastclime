#-------------------------------------------------------------------------------#
# Package: fastclime                                                            #
# fastclime.generator(): graph visualization                                    #
# Authors: Haotian Pang, Han Liu and Robert Vanderbei                           #
# Emails: <hpang@princeton.edu>, <hanliu@princeton.edu> and <rvdb@princetonedu> #
# Date: April 22nd 2016                                                           #
# Version: 1.4.1					                                            #
#-------------------------------------------------------------------------------#

#' @title Graph Visualization for Fastclime
#' @description Plots the estimated precision matrix as a graph
#' @export

fastclime.plot <- function(
  G,
  epsflag = FALSE,
  graph.name = "default",
  cur.num = 1,
  location = NULL
) {
  if (is.null(location)) {
    location <- getwd()
  }
  diag(G) <- 0
  g <- graph_from_adjacency_matrix(
    as.matrix(G != 0),
    mode = "undirected",
    diag = FALSE
  )
  layout.grid <- layout_with_fr(g)

  if (isTRUE(epsflag)) {
    postscript(
      file.path(
        location,
        paste(paste(graph.name, cur.num, sep = ""), "eps", sep = ".")
      ),
      width = 8.0,
      height = 8.0
    )
    on.exit(dev.off(), add = TRUE)
    par(mfrow = c(1, 1))
  } else {
    old_par <- par(mfrow = c(1, 1))
    on.exit(par(old_par), add = TRUE)
  }
  plot(
    g,
    layout = layout.grid,
    edge.color = 'gray50',
    vertex.color = "red",
    vertex.size = 2,
    vertex.label = NA
  )
  return(invisible(NULL))
}
