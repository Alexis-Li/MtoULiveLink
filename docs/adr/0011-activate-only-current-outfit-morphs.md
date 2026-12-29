# Activate only Morphs accepted for the current outfit

Each Model preview binding uses one Driver Skeletal Mesh containing exactly
one current outfit. This can be the production full-character mesh or an
equivalent garment-only mesh. Maya discovers BlendShapes only from the
effectively visible character and selected outfit context.

Connection negotiation combines the Morph names on the Generated Preview,
Primary Driver and enabled Additional Parts. With BS transmission enabled,
the Accepted Preview Morph set is the intersection of that union and the
Maya manifest. No outfit-name or node-prefix filter applies. Comparing the
original and generated garments does not renegotiate the accepted set.

Unreal applies streamed values only to Morph Targets with accepted names.
An accepted name found on just one mesh still drives that mesh. Generated
Morphs outside the Accepted Preview Morph set remain at zero.
A partial intersection produces a visible warning listing Maya-only and
Unreal-only names and counts.

With BS transmission enabled, the meaning of an empty intersection depends
on the outfit's manifest.

- An intentionally empty manifest declares a bone-driven outfit with zero
  BlendShape names. The session is Ready with an empty Accepted Preview Morph
  set. No placeholder curve or synthetic manifest entry is needed or added.
- Only a non-empty manifest with no matching names blocks BS transmission
  with `PREVIEW_MORPH_MISMATCH`.

Disabling BS transmission on an outfit that declares BlendShapes explicitly
selects a labelled bone-only diagnostic. It is excluded from model acceptance.
