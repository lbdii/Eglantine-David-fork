# Serveur des salons d'Eglantine David'fork

Petit annuaire : liste des salons publics, amis connectés, invitations, et mise en relation de deux
joueurs. Aucune partie ne passe par lui : les ordinateurs se parlent directement.

Il tourne sur l'offre gratuite de Cloudflare (Workers + Durable Objects) :

    npm install
    npx wrangler login
    npx wrangler deploy

La dernière commande affiche son adresse, à donner à l'émulateur.

Page de statut (facultative) : `https://…workers.dev/statut`, protégée par le mot de passe choisi avec

    npx wrangler secret put STATUT

(8 caractères au moins ; le nom d'utilisateur demandé par le navigateur peut rester vide). Elle ne
montre que des nombres : joueurs, salons, jeux en cours, et les totaux des 30 derniers jours.

Ce qu'il garde : des totaux par jour, sans rien qui dise de qui il s'agit, et les demandes d'amis qui attendent une réponse (30 jours). Le reste (pseudo, jeu en
cours, adresse internet) disparaît dès que le joueur se déconnecte. L'adresse internet d'un hôte
n'est donnée qu'à ceux qui entrent dans son salon.
