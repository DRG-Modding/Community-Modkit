# Meadload

Supports:
- Animation sequence
- Skeletal mesh
- Animation blueprint (stubs only)
- Widget blueprint
- Blueprint

Plugin depends on some engine changes in: https://github.com/Buckminsterfullerene02/UnrealEngine/tree/sn2-5.7 (reconstructs based on data in cooked assets, so needs cooked engine). Tested on Subnautica 2

Obviously the copies do not contain any editor-only data that is stripped from the cooked assets, so some things you might expect to be in those assets are gone.

The generated blueprint code is a best guess reconstruction, NOT original source code, and may be inaccurate or cause compile errors. 

Use `-run=MeatloadRoundTrip -Dump -Name=<asset> -Out=<dir>` command to dump info of a specific uncooked blueprint to get more info on it, in case it fails to compile or looks wrong.

Test cases (for Subnautica2 project) in `Tests/Content/Mods/BPRoundTrip`, alongside the other provided tooling, are cooked then mounted back to another project as cooked assets, where the make uncooked bp copy is ran on them and the generated ones are compared against the original tests. This is to test that blueprints are "round trippable" (thanks trumank for the idea).

Does macro resolution and node layout properly, which other solutions I've seen cannot do even closely as well as this can. 

## Credits

- [UEBlueprintGraphViewer](https://github.com/glgen/UEBlueprintGraphViewer), this tool does an excellent job at node layout algorithm
- trumank for ideas and learnings when he worked on the problem years ago (such as on the macro resolution problem)
- Archengius for nearly making this tool last year but then deciding never to finish or release it, that would've been 100x better than anything anyone else could do
- Narknon for the name suggestion (it's like jmap, which was formerly called meatloaf, but with a typo mwahahahaha)
- Obviously opus 5.5 for the round trip testing automation and some of the source code for the graph generation